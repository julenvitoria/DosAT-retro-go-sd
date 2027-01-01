/*
 * BIOS services: INT 10h video, INT 16h keyboard, INT 1Ah time.
 *
 * These read and write the same BIOS Data Area a real machine keeps at
 * 0040:0000, because DOS programs read it directly as often as they call the
 * interrupt -- the tick count at 0040:006C and the keyboard buffer at
 * 0040:001E in particular. Servicing the call without maintaining the BDA
 * would work until the first program that peeks instead of calls.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"
#include "x86_video_planar.h"
#include "x86_pad.h"

#define BDA          0x400u
#define BDA_KB_HEAD  (BDA + 0x1A)
#define BDA_KB_TAIL  (BDA + 0x1C)
#define BDA_KB_BUF   (BDA + 0x1E)   /* 16 word entries */
#define BDA_KB_END   (BDA + 0x3E)
#define BDA_MODE     (BDA + 0x49)
#define BDA_COLS     (BDA + 0x4A)
#define BDA_TICKS    (BDA + 0x6C)
#define BDA_EQUIP    (BDA + 0x10)   /* equipment word (INT 11h)      */
#define BDA_MEMSIZE  (BDA + 0x13)   /* conventional memory in KB     */
#define BDA_CRTC     (BDA + 0x63)   /* CRTC base port, 3D4h or 3B4h  */
#define BDA_KB_LO    (BDA + 0x80)   /* ring bounds, offsets in seg 40 */
#define BDA_KB_HI    (BDA + 0x82)

/*
 * What machine we are, in one place.
 *
 * Every route a program can take to this fact -- INT 11h, INT 12h, INT 15h,
 * a direct peek at the BDA -- reads the SAME bytes, so no two of them can
 * disagree. The alternative was measured on the shipping core: the tier-1
 * harness wrote 0040:0013 itself and the real core never wrote it at all, so
 * the number a guest peeked was 640 under test and 0 in the product.
 *
 * The equipment word describes this machine honestly and not a generic PC:
 *
 *   bit 0      one .dsk is mounted, so an IPL diskette IS installed
 *   bit 1      no coprocessor -- D8-DF still exit the interpreter
 *   bits 4-5   10b, initial video mode 80x25 COLOUR. This is where "CGA-class
 *              colour adapter" is actually reported; 11b would claim mono,
 *              and we deliberately do not decode the 3B4h mono alias
 *   bits 6-7   00b, one floppy drive
 *   bit 12     a game adapter, only with `joystick = on` (x86_pad.h): without
 *              it port 0x201 floats high, and a program told otherwise waits
 *              on an axis timer that never fires
 *   rest       no serial, no parallel, no DMA claims
 */
#define EQUIP_WORD   0x0021u

/* Conventional memory in KB. Set by the core from the SIZE IT ACTUALLY
   ALLOCATED, so INT 12h cannot outlive a change to GUEST_RAM_SIZE. 640 is the
   default because that is what a DOS game expects and what the bare-metal
   harness gives it. */
uint32_t x86_bios_conv_kb = 640;

/* Extended memory (above 1 MB) in KB, and it is now 64 rather than 0.
 *
 * THIS NUMBER IS BACKED, WHICH IS THE ONLY REASON IT CHANGED. The sixteen
 * pages at 1 MB -- the HMA, 0x100000-0x110000 -- are real pageable guest pages
 * whenever the A20 gate is open (x86_mem_wrap_1mb()). Nothing above 0x110000
 * is, so 64 is the whole of it and reporting more would be the lie this
 * comment used to be protecting against.
 *
 * A20 IS NOT PART OF THE ANSWER. The memory exists; the gate is the guest's to
 * open, and a BIOS that reported 0 KB while masked would tell a program the
 * machine has no extended memory at the exact moment the program is deciding
 * whether to go looking for it. Real BIOSes size it once at POST too.
 *
 * AH=87h (move block to extended memory) stays refused, and honestly: CF=1,
 * AH=86h. A program told "64 KB, and I cannot move a block into it" is told
 * the truth twice. AH=89h (switch to protected mode) IS built: see
 * bios_pm_switch(). */
#define EXT_MEM_KB   (X86_HMA_PAGES * 4u)   /* 16 pages x 4 KB = 64 KB */

static uint8_t bda_r8(uint32_t lin)
{
    uint8_t *p = x86_guest_ptr(lin, 1);
    return p ? *p : 0;
}
static void bda_w8(uint32_t lin, uint8_t v)
{
    uint8_t *p = x86_guest_ptr(lin, 1);
    if (p) *p = v;
}
static uint16_t bda_r16(uint32_t lin)
{
    uint8_t *p = x86_guest_ptr(lin, 2);
    return p ? (uint16_t)(p[0] | (p[1] << 8)) : 0;
}
static void bda_w16(uint32_t lin, uint16_t v)
{
    uint8_t *p = x86_guest_ptr(lin, 2);
    if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
}
static uint32_t bda_r32(uint32_t lin)
{
    uint8_t *p = x86_guest_ptr(lin, 4);
    return p ? (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24)) : 0;
}
static void bda_w32(uint32_t lin, uint32_t v)
{
    uint8_t *p = x86_guest_ptr(lin, 4);
    if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
             p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
}

/*
 * The two BDA fields the renderer selects on: 0040:0049 mode, 0040:004A
 * columns. Exported because the video layer must read what the BIOS PUBLISHES
 * rather than a copy of its own -- a program is free to set the mode and then
 * be believed, and the previous port's whole mode-detection design is "read the
 * BDA, never the 0x3D8 register" (references/8086tiny/docs/video/03).
 *
 * Returns 0 if the BDA page is not backed, which is a real possibility on
 * silicon (every bda_w* here already tolerates it), and the caller then keeps
 * whatever mode it last had rather than believing a zero.
 */
int x86_bios_bda_video(uint8_t *mode, uint16_t *cols)
{
    uint8_t *p = x86_guest_ptr(BDA_MODE, 3);
    if (!p)
        return 0;
    *mode = p[0];
    *cols = (uint16_t)(p[1] | (p[2] << 8));
    return 1;
}

/* ...and for a program that set its mode with the ports (cga_by_hand). */
X86_UC_TEXT(x86_bios_bda_video_set) void x86_bios_bda_video_set(uint8_t mode, uint16_t cols)
{
    uint8_t *p = x86_guest_ptr(BDA_MODE, 3);
    if (!p)
        return;
    p[0] = mode;
    p[1] = (uint8_t)cols;
    p[2] = (uint8_t)(cols >> 8);
}

/* --------------------------------------------------------------------------
 * Keyboard buffer, shared by the INT 09h handler (producer) and INT 16h
 * (consumer). It is the real 16-entry ring at 0040:001E so a program reading
 * the BDA directly sees the same thing INT 16h reports.
 */
/* Modifier state as the controller sees it. Not derived from the BDA: a guest
   may write 0040:0017 itself, and a real 8042 does not read the guest's mind. */
static uint8_t kbd_flags;         /* bit0 RSHIFT, 1 LSHIFT, 2 CTRL, 3 ALT */

void x86_kb_push(uint8_t scancode, uint8_t ascii)
{
    uint16_t tail = bda_r16(BDA_KB_TAIL);
    uint16_t next = (uint16_t)(tail + 2);
    if (next >= (BDA_KB_END - BDA))
        next = (uint16_t)(BDA_KB_BUF - BDA);
    if (next == bda_r16(BDA_KB_HEAD))
        return;                      /* full: a real BIOS beeps and drops */
    bda_w16(BDA + tail, (uint16_t)(ascii | (scancode << 8)));
    bda_w16(BDA_KB_TAIL, next);
    x86_kb_pushes++;
}

/* Ring bookkeeping, host-readable. "The guest polls INT 16h forever" has two
   very different causes -- nothing was ever queued, or something is taking the
   key out from under it -- and only a count of what the PRODUCER and each
   CONSUMER did can tell them apart. */
volatile uint32_t x86_kb_pushes = 0;      /* keys queued by INT 09h        */
volatile uint32_t x86_kb_pops = 0;        /* keys dequeued (AH=00, DOS)    */
volatile uint32_t x86_kb_peek_hits = 0;   /* peeks that found a key        */

static int kb_peek(uint16_t *out)
{
    uint16_t head = bda_r16(BDA_KB_HEAD);
    if (head == bda_r16(BDA_KB_TAIL))
        return 0;
    *out = bda_r16(BDA + head);
    x86_kb_peek_hits++;
    return 1;
}

static int kb_pop(uint16_t *out)
{
    uint16_t head = bda_r16(BDA_KB_HEAD);
    if (head == bda_r16(BDA_KB_TAIL))
        return 0;
    x86_kb_pops++;
    *out = bda_r16(BDA + head);
    head = (uint16_t)(head + 2);
    if (head >= (BDA_KB_END - BDA))
        head = (uint16_t)(BDA_KB_BUF - BDA);
    bda_w16(BDA_KB_HEAD, head);
    return 1;
}

void x86_bios_init(void)
{
    /* The BDA fields we maintain. Mode 3 is what a PC boots into. */
    bda_w16(BDA_KB_HEAD, BDA_KB_BUF - BDA);
    bda_w16(BDA_KB_TAIL, BDA_KB_BUF - BDA);
    bda_w8(BDA_MODE, 0x03);
    bda_w16(BDA_COLS, 80);
    kbd_flags = 0;
    bda_w8(BDA + 0x17, 0);
    bda_w8(BDA + 0x18, 0);

    /*
     * The machine description. None of these were written before, and a zero
     * here is not "unknown" to a DOS program -- it is an ANSWER, and a wrong
     * one: 0 KB of conventional memory, no floppy, no display adapter, and a
     * keyboard ring that wraps at offset 0 (i.e. over the interrupt vector
     * table). Every field below is read back by tests/test_sysinfo.py through
     * both routes a program has to it.
     */
    bda_w16(BDA_EQUIP, EQUIP_WORD | (x86_joy ? 0x1000u : 0u));
    bda_w8(BDA + 0x96, 0x10);       /* a 101-key keyboard: AH=10h is there */
    bda_w16(BDA_MEMSIZE, (uint16_t)x86_bios_conv_kb);
    /* Where the display adapter lives. 3D4h is the colour pair, which is the
       one we decode -- vga_mono_decoded() deliberately keeps 3B4h silent, and
       a program that finds the base port here must not be sent to the alias
       that answers 0xFF (that overshoot cost Wolf3D 32,000 polls of 0x3BA). */
    bda_w16(BDA_CRTC, 0x3D4);
    /* The keyboard ring's own bounds. INT 16h and INT 09h wrap on the
       compile-time 0x1E/0x3E, but DOS and a program that manipulates the ring
       directly compute the wrap from THESE words -- reading 0 for both makes
       every offset in the ring look out of range. */
    bda_w16(BDA_KB_LO, BDA_KB_BUF - BDA);
    bda_w16(BDA_KB_HI, BDA_KB_END - BDA);
    /* Video page geometry, for the same class of reader. */
    bda_w16(BDA + 0x4C, 0x1000);        /* bytes per page */
    bda_w16(BDA + 0x4E, 0);             /* current page start */
    bda_w8(BDA + 0x62, 0);              /* active page */
    /* The EGA/VGA block, what a VGA BIOS leaves after POST: rows-1, character
       height, EGA info (256 KB, adapter active), switches, VGA flags. All zero
       read as "no EGA" to QuickBASIC, whose SCREEN 9 checks 0x487 and died
       with "Illegal function call" in Sokoban 94. */
    bda_w8(BDA + 0x84, 24);
    bda_w16(BDA + 0x85, 16);
    bda_w8(BDA + 0x87, 0x60);
    bda_w8(BDA + 0x88, 0x09);
    bda_w8(BDA + 0x89, 0x11);
    /* Keep the renderer and the BDA agreeing. They did not: the BDA said mode
       3 (text, what a PC boots into) while the renderer stayed on mode 4, so a
       guest that never calls INT 10h AH=00 had its text cells drawn as 2bpp
       graphics. */
    x86_video_set_mode(0x03);
    bda_w32(BDA_TICKS, 0);
}

/* 18.2 Hz, driven by the frame loop. */
void x86_bios_tick(void)
{
    bda_w32(BDA_TICKS, bda_r32(BDA_TICKS) + 1u);
    /* The diskette motor-off countdown at 0040:0040. The real INT 08h
       decrements it every tick and stops the motors (0040:003F) at zero, and
       programs use it as a one-tick delay: Ironman Super Off Road writes 1 and
       spins until it reads 0 -- forever here, with the speaker on. */
    uint8_t m = bda_r8(BDA + 0x40);
    if (m && --m == 0)
        bda_w8(BDA + 0x3F, (uint8_t)(bda_r8(BDA + 0x3F) & 0xF0u));
    bda_w8(BDA + 0x40, m);
}

/* --------------------------------------------------------------------------
 * INT 09h -- the BIOS keyboard interrupt.
 *
 * Only reached while the guest is still using the BIOS vector. A game that
 * installs its own INT 09h replaces the IVT entry, our stub is never called,
 * and it reads port 0x60 itself -- which is the whole reason the keyboard is
 * modelled at the port level rather than as an INT 16h shim.
 */
static const uint8_t sc_to_ascii[128] = {
    0,    27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 8,  9,
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', 13,  0,
    'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', 39, '`',
    0,   92,  'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,  '*',
    0,   ' ',
};

/*
 * The SHIFTED half of the same table, as pairs rather than as a second 128-byte
 * array: 21 pairs is 43 bytes of rodata against 128, and the pairing is exactly
 * what is printed on the key.
 *
 * This exists because the on-screen keyboard needs it. Without a shift decode
 * the BDA ring receives '1' for a key labelled '!' and 'a' for 'A' -- the same
 * class of silent wrong answer the previous port's osk_needs_shift() comment
 * calls "the single most likely thing to get silently wrong here", only on our
 * side of the wire. The OSK sends a real Left-Shift make/break around the key
 * (x86_osk.c), so the decode has to be here, in the handler that reads the
 * port, and not in the OSK.
 */
static const char sc_shift_pairs[] =
    "1!2@3#4$5%6^7&8*9(0)-_=+[{]}" ";:" "'\"" "`~" "\\|" ",<.>/?";

uint8_t x86_kbd_ascii(uint8_t sc, int shift)
{
    uint8_t base = (sc < sizeof(sc_to_ascii)) ? sc_to_ascii[sc] : 0;
    if (!shift || !base)
        return base;
    if (base >= 'a' && base <= 'z')
        return (uint8_t)(base - 'a' + 'A');
    for (unsigned i = 0; sc_shift_pairs[i]; i += 2)
        if ((uint8_t)sc_shift_pairs[i] == base)
            return (uint8_t)sc_shift_pairs[i + 1];
    return base;
}

volatile uint32_t x86_bios_int16_calls = 0;  /* guest polls of INT 16h */

static uint8_t kbd_e0;          /* the last byte from the controller was E0 */

int x86_bios_kbd_irq(void)
{
    /* The BIOS handler EOIs its level -- the in-service bit is what keeps the
       controller from loading the next code under a handler still reading. */
    x86_pic_eoi_level(1);
    /* Read the controller exactly as a real handler does, so the queue drains
       through the same path whichever handler is installed. */
    const uint8_t sc = (uint8_t)x86_port_read(0x60, 1);
    return x86_hle_kb15(sc) ? 1 : x86_bios_kbd_key(sc);
}

/* What the BIOS makes of one byte from the controller: after INT 15h AH=4Fh
   when a program is listening there (x86_hle_kb15). */
int x86_bios_kbd_key(uint8_t sc)
{
    uint8_t make = (uint8_t)(sc & 0x7F);
    uint8_t bit = 0;

    /* Modifiers are STATE, not characters: a real BIOS updates 0040:0017 and
       buffers nothing, on make and on break alike. Handling the break half is
       what stops a Shift from latching down forever after one shifted key. */
    switch (make) {
    case 0x2A: bit = 0x02; break;    /* left shift  */
    case 0x36: bit = 0x01; break;    /* right shift */
    case 0x1D: bit = 0x04; break;    /* ctrl        */
    case 0x38: bit = 0x08; break;    /* alt         */
    default:   break;
    }
    if (bit) {
        if (sc & 0x80)
            kbd_flags &= (uint8_t)~bit;
        else
            kbd_flags |= bit;
        /* The BDA copy, which is what INT 16h AH=02 and every program that
           peeks 0040:0017 reads. The LOCK bits there are the program's as
           much as ours and are kept: see below. */
        bda_w8(BDA + 0x17, (uint8_t)((bda_r8(BDA + 0x17) & 0xF0u) | kbd_flags));
        return 1;
    }

    if (sc == 0xE0u) {               /* a grey key follows: never a keypad digit */
        kbd_e0 = 1;
        return 1;
    }
    if (sc & 0x80) {
        kbd_e0 = 0;
        return 1;                    /* break code: nothing to buffer */
    }
    {
        /* NUM LOCK AND CAPS LOCK ARE READ FROM 0040:0017, where a program may
           have set them itself. Big Top (1983) writes 60h there at start-up and
           then accepts only AL='4' with AH=4Bh -- the keypad WITH Num Lock --
           so with the bits ignored every move was "WRONG KEY" (console,
           2026-12-04). Shift inverts each, as on the real handler. */
        const uint8_t locks = bda_r8(BDA + 0x17);
        const int shift = (kbd_flags & 0x03) != 0;
        uint8_t ch = x86_kbd_ascii(sc, shift);
        if (make >= 0x47u && make <= 0x53u && !kbd_e0) {
            if (((locks & 0x20u) != 0) != shift)
                ch = (uint8_t)"789-456+1230."[make - 0x47u];
        } else if ((locks & 0x40u) && ch) {
            if (ch >= 'a' && ch <= 'z') ch = (uint8_t)(ch - 'a' + 'A');
            else if (ch >= 'A' && ch <= 'Z') ch = (uint8_t)(ch - 'A' + 'a');
        }
        kbd_e0 = 0;
        x86_kb_push(sc, ch);
    }
    return 1;
}

/* --------------------------------------------------------------------------
 * INT 10h
 */
static int bios_video(uint8_t func);
int x86_bios_video(uint8_t func)
{
    /* The page a text call names in BH, or the one on the screen; and back to that. */
    const unsigned bh = (cpu_state_ptr->regs[3] >> 8) & 0xFFu;
    if (func >= 0x02 && func <= 0x13)
        x86_video_text_page(func <= 0x03 || (func >= 0x08 && func <= 0x0A) || func == 0x13
                            ? bh : bda_r8(BDA + 0x62));
    const int r = bios_video(func);
    if (func >= 0x02 && func <= 0x13)
        x86_video_text_page(bda_r8(BDA + 0x62));
    return r;
}

/* What a mode set leaves in the BIOS data: the page's size, the letters' height. */
static void bda_mode_facts(uint8_t m)
{
    static const uint8_t size[] = { 0x08, 0x08, 0x10, 0x10, 0x40, 0x40, 0x40, 0x10, 0, 0, 0, 0, 0,
                                    0x20, 0x40, 0x80, 0x80, 0xA0, 0xA0, 0x20 };
    bda_w8(BDA + 0x4C, 0);
    bda_w8(BDA + 0x4D, m < sizeof size ? size[m] : 0x10);
    bda_w16(BDA + 0x4E, 0);
    for (unsigned i = 0; i < 16; i++)
        bda_w8(BDA + 0x50 + i, 0);
    bda_w16(BDA + 0x60, 0x0607);
    bda_w8(BDA + 0x62, 0);
    bda_w8(BDA + 0x85, (m >= 4 && m <= 6) || m == 0x0D || m == 0x0E || m == 0x13 ? 8
                       : m == 0x0F || m == 0x10 ? 14 : 16);
}

static int bios_video(uint8_t func)
{
    switch (func) {
    case 0x00: {                    /* set mode */
        /* Bit 7 of AL is "do not clear the display" (EGA and later); the mode
           number is the low seven bits. */
        uint8_t mode = (uint8_t)(cpu_state_ptr->regs[0] & 0x7F);
        x86_video_set_mode_ex(mode, (cpu_state_ptr->regs[0] & 0x80) != 0);
        /* Publish what the renderer actually adopted, not what was asked for:
           a mode we cannot render leaves the previous one up, and the BDA has
           to agree with the screen or the next frame's BDA re-read undoes it. */
        bda_w8(BDA_MODE, x86_video_mode());
        bda_w16(BDA_COLS, x86_video_text_cols());
        if (x86_video_mode() == mode) {
            bda_mode_facts(mode);
            /* "not cleared" is kept here, and AH=0Fh answers with it */
            bda_w8(BDA + 0x87, (uint8_t)((bda_r8(BDA + 0x87) & 0x7Fu) | (cpu_state_ptr->regs[0] & 0x80u)));
        }
        return 1;
    }
    case 0x0F:                      /* get mode */
        x86_set_al((uint8_t)(bda_r8(BDA_MODE) | (bda_r8(BDA + 0x87) & 0x80u)));
        x86_set_ah((uint8_t)bda_r16(BDA_COLS));
        cpu_state_ptr->regs[3] = (cpu_state_ptr->regs[3] & 0xFFFF00FFu)
                               | ((uint32_t)bda_r8(BDA + 0x62) << 8);
        return 1;
    case 0x02:                      /* set cursor position */
        x86_video_set_cursor((uint8_t)(cpu_state_ptr->regs[2] & 0xFF),
                             (uint8_t)((cpu_state_ptr->regs[2] >> 8) & 0xFF));
        return 1;
    case 0x03:                      /* get cursor position */
        x86_set_cx(bda_r16(BDA + 0x60));
        x86_set_dx(x86_video_get_cursor());
        return 1;
    case 0x06:                      /* scroll up */
    case 0x07:                      /* scroll down */
        if (x86_video_int10_scroll(func))
            return 1;
        x86_hle_unhandled_vector = 0x10;    /* AH=07h in graphics */
        x86_hle_unhandled_func = func;
        return 0;
    case 0x11:                      /* character generator */
        /* AL=30h: return a pointer to a font. A CGA BIOS has no AH=11h at all,
           so leaving it unanswered left ES:BP holding the caller's own garbage
           and a program that reads through it walked into memory it does not
           own. We do have an 8x8 font and it is mapped at F000:F000. */
        if ((cpu_state_ptr->regs[0] & 0xFF) == 0x30) {
            /* BH=0/1 ask for the INT 1Fh / 43h vectors themselves; every
               other BH is a ROM font, and the 8x8 one is the one we have. */
            unsigned bh = (cpu_state_ptr->regs[3] >> 8) & 0xFF;
            uint16_t seg = 0xF000, off = 0xF000;
            if (bh <= 1u) {
                uint32_t v = bda_r32(bh ? 0x43u * 4u : 0x1Fu * 4u);
                off = (uint16_t)v;
                seg = (uint16_t)(v >> 16);
            }
            cpu_state_ptr->segs[0].sel  = seg;
            cpu_state_ptr->segs[0].base = (uint32_t)seg << 4;
            cpu_state_ptr->segs[0].limit = 0xFFFF;
            cpu_state_ptr->regs[5] = off;           /* ES:BP */
            x86_set_cx(8);                          /* bytes per character */
            cpu_state_ptr->regs[2] =
                (cpu_state_ptr->regs[2] & 0xFFFFFF00u) | 24;   /* DL = rows-1 */
            return 1;
        }
        /* The character set LOADS: 00h-04h and 10h-14h for a text screen (a
           program's own set is shown, x86_video_load_font()), 20h-24h for a
           graphics one, accepted and no more. */
        x86_video_load_font();
        return 1;
    case 0x08:                      /* read char + attribute at cursor */
        /* Unimplemented, this returned nothing and left AX holding whatever
           the caller had -- and a program that probes the display this way
           then believes the garbage. */
        cpu_state_ptr->regs[0] = (cpu_state_ptr->regs[0] & 0xFFFF0000u)
                               | x86_video_read_cell();
        return 1;
    case 0x09:                      /* write char + attribute at cursor */
    case 0x0A:
        x86_video_putc_attr((uint8_t)(cpu_state_ptr->regs[0] & 0xFF),
                            func == 0x0A && x86_video_is_text()
                            ? 0x100u : cpu_state_ptr->regs[3] & 0xFFu,
                            (uint16_t)(cpu_state_ptr->regs[1] & 0xFFFF));
        return 1;
    case 0x0E:                      /* teletype output */
        x86_video_teletype_c((uint8_t)(cpu_state_ptr->regs[0] & 0xFF),
                             (uint8_t)(cpu_state_ptr->regs[3] & 0x7F));
        return 1;
    case 0x0D:
        if (bda_r8(BDA_MODE) >= 0x0D)
            return x86_hle_rom_jump(0xF880);
        x86_set_al(x86_video_getpixel((uint16_t)cpu_state_ptr->regs[1],
                                      (uint16_t)cpu_state_ptr->regs[2]));
        return 1;
    case 0x0C:                      /* write graphics pixel */
        if (bda_r8(BDA_MODE) >= 0x0D)
            return x86_hle_rom_jump(0xF880);
        x86_video_putpixel((uint16_t)(cpu_state_ptr->regs[1] & 0xFFFF),
                           (uint16_t)(cpu_state_ptr->regs[2] & 0xFFFF),
                           (uint8_t)(cpu_state_ptr->regs[0] & 0xFF));
        return 1;
    case 0x0B:                      /* set palette / background */
        x86_video_set_palette_bios(
            (uint8_t)((cpu_state_ptr->regs[3] >> 8) & 0xFF),
            (uint8_t)(cpu_state_ptr->regs[3] & 0xFF));
        return 1;
    case 0x13: {                    /* write string (AT BIOS) */
        /* ES:BP string, CX length, DH/DL row/col, BL attribute, AL bit 0 =
           leave the cursor after the string, bit 1 = the string carries its
           own attribute byte after every character. Rick Dangerous 2 prints
           with it at start-up; unanswered, its text never appeared. Control
           characters go through the teletype, as the BIOS does. */
        uint8_t  mode = (uint8_t)(cpu_state_ptr->regs[0] & 0xFF);
        uint8_t  attr = (uint8_t)(cpu_state_ptr->regs[3] & 0xFF);
        uint16_t n    = (uint16_t)(cpu_state_ptr->regs[1] & 0xFFFF);
        uint16_t bp   = (uint16_t)(cpu_state_ptr->regs[5] & 0xFFFF);
        uint32_t es   = cpu_state_ptr->segs[0].base;
        uint16_t saved = x86_video_get_cursor();
        uint8_t  col  = (uint8_t)(cpu_state_ptr->regs[2] & 0xFF);
        uint8_t  row  = (uint8_t)((cpu_state_ptr->regs[2] >> 8) & 0xFF);
        uint8_t  cols = (uint8_t)x86_video_text_cols();
        x86_video_set_cursor(col, row);
        for (uint16_t i = 0; i < n; i++) {
            const uint8_t *p = x86_guest_ptr(es + (uint16_t)(bp++), 1);
            uint8_t ch = p ? *p : ' ';
            if (mode & 2) {
                const uint8_t *a = x86_guest_ptr(es + (uint16_t)(bp++), 1);
                attr = a ? *a : attr;
            }
            if (ch == 7 || ch == 8 || ch == 10 || ch == 13) {
                x86_video_teletype(ch);
                uint16_t c = x86_video_get_cursor();
                col = (uint8_t)(c & 0xFF);
                row = (uint8_t)(c >> 8);
                continue;
            }
            x86_video_putc_attr(ch, attr, 1);
            if (++col >= cols) {
                col = 0;
                if (++row > 24) {
                    x86_video_scroll(1, attr);
                    row = 24;
                }
            }
            x86_video_set_cursor(col, row);
        }
        if (!(mode & 1))
            x86_video_set_cursor((uint8_t)(saved & 0xFF), (uint8_t)(saved >> 8));
        return 1;
    }
    case 0x01:                      /* set cursor shape: kept, not drawn */
        bda_w16(BDA + 0x60, (uint16_t)cpu_state_ptr->regs[1]);
        return 1;
    case 0x05: {                    /* set active page */
        /* The page is nothing but the CRTC display start, which the renderer
           follows, and a game that draws into page 1 and flips with this call
           shows nothing at all when it is ignored -- California Games' EGA
           option draws at A000:2000 (2026-12-12). In text the start counts
           cells, two bytes each. */
        unsigned page = cpu_state_ptr->regs[0] & 0xFFu;
        unsigned mode = bda_r8(BDA_MODE) & 0x7Fu;
        unsigned size = mode == 0x0D ? 0x2000u : mode == 0x0E ? 0x4000u
                      : mode == 0x10 ? 0x8000u : mode <= 3 ? bda_r16(BDA + 0x4C) : 0u;
        if (!size || page >= (mode <= 3 ? 0x8000u : 0x10000u) / size)
            return 1;
        const unsigned at = mode <= 3 ? page * size / 2u : page * size;
        bda_w8(BDA + 0x62, (uint8_t)page);
        bda_w16(BDA + 0x4E, (uint16_t)(page * size));
        x86_port_write(0x3D4, 0x0C, 1);
        x86_port_write(0x3D5, at >> 8, 1);
        x86_port_write(0x3D4, 0x0D, 1);
        x86_port_write(0x3D5, at & 0xFFu, 1);
        return 1;
    }
    /*
     * AH=10h -- VGA palette / DAC. Implemented as calls into the SAME DAC the
     * 0x3C8/0x3C9 ports drive, so there is one palette model and not two that
     * can disagree about what colour an index is. A title that loads its
     * palette through the BIOS and one that streams it to the ports must end
     * up in the same place.
     */
    case 0x10: {
        unsigned al = cpu_state_ptr->regs[0] & 0xFF;
        if (al == 0x13)             /* select DAC page: one page here */
            return 1;
        if (al == 0x1A) {           /* get DAC page: paging off, page 0 */
            x86_set_bx(0);
            return 1;
        }
        if (al == 0x18) {           /* set PEL mask */
            x86_vga_dac_set_mask((uint8_t)cpu_state_ptr->regs[3]);
            return 1;
        }
        if (al == 0x19) {           /* read PEL mask into BL */
            cpu_state_ptr->regs[3] = (cpu_state_ptr->regs[3] & ~0xFFu) | x86_vga_dac_get_mask();
            return 1;
        }
        if (al == 0x1B) {           /* grey-scale sum: module VBIOS */
            (void)x86_mod_call(0x10, 0x10, al);
            return 1;
        }
        if (al == 0x10) {           /* set one DAC register: BX=index, DH/CH/CL */
            uint8_t rgb[3];
            rgb[0] = (uint8_t)((cpu_state_ptr->regs[2] >> 8) & 0xFF);   /* DH R */
            rgb[1] = (uint8_t)((cpu_state_ptr->regs[1] >> 8) & 0xFF);   /* CH G */
            rgb[2] = (uint8_t)( cpu_state_ptr->regs[1]       & 0xFF);   /* CL B */
            x86_vga_dac_set_block(cpu_state_ptr->regs[3] & 0xFF, 1, rgb);
            return 1;
        }
        if (al == 0x12) {           /* set a BLOCK: BX=first, CX=count, ES:DX */
            unsigned first = cpu_state_ptr->regs[3] & 0xFFFF;
            unsigned count = cpu_state_ptr->regs[1] & 0xFFFF;
            uint32_t lin = cpu_state_ptr->segs[0].base
                         + (cpu_state_ptr->regs[2] & 0xFFFF);
            if (first > 255u) return 1;
            if (count > 256u - first) count = 256u - first;
            /* Up to 768 bytes, so it ALWAYS spans several 4 KB granules and
               x86_guest_ptr() would refuse it outright -- silently leaving the
               palette at whatever it was. Copy it out granule-aware instead.
               This is the call a 256-colour game uses to install its whole
               palette in one go. */
            uint8_t blk[3 * 64];
            for (unsigned done = 0; done < count; ) {
                unsigned n = count - done;
                if (n > 64u) n = 64u;
                if (x86_guest_copy_out(blk, lin + done * 3u, n * 3u) != n * 3u)
                    break;
                x86_vga_dac_set_block(first + done, n, blk);
                done += n;
            }
            return 1;
        }
        if (al == 0x15 || al == 0x17) {   /* read one / read a block */
            /* Reads go through the port side's own index+stream so a
               read-modify-write fade sees exactly what it wrote. */
            unsigned first = (al == 0x15) ? (cpu_state_ptr->regs[3] & 0xFF)
                                          : (cpu_state_ptr->regs[3] & 0xFFFF);
            unsigned count = (al == 0x15) ? 1u
                                          : (cpu_state_ptr->regs[1] & 0xFFFF);
            if (first > 255u) return 1;
            if (count > 256u - first) count = 256u - first;
            x86_vga_dac_set_read_index((uint8_t)first);
            if (al == 0x15) {
                uint8_t r = x86_vga_dac_read();
                uint8_t g = x86_vga_dac_read();
                uint8_t b = x86_vga_dac_read();
                cpu_state_ptr->regs[2] =
                    (cpu_state_ptr->regs[2] & 0xFFFF00FFu) | ((uint32_t)r << 8);
                cpu_state_ptr->regs[1] =
                    (cpu_state_ptr->regs[1] & 0xFFFF0000u)
                    | ((uint32_t)g << 8) | b;
            } else {
                uint32_t lin = cpu_state_ptr->segs[0].base
                             + (cpu_state_ptr->regs[2] & 0xFFFF);
                uint8_t blk[3 * 64];
                for (unsigned done = 0; done < count; ) {
                    unsigned n = count - done;
                    if (n > 64u) n = 64u;
                    for (unsigned i = 0; i < n * 3u; i++)
                        blk[i] = x86_vga_dac_read();
                    if (x86_guest_copy_in(lin + done * 3u, blk, n * 3u)
                        != n * 3u)
                        break;
                    done += n;
                }
            }
            return 1;
        }
        /* AL=00-03 / 07-09: the EGA 16-colour PALETTE REGISTERS, i.e. the
           attribute controller the EGA/16-colour renderer reads. They were
           accepted and ignored on the belief that there was no attribute
           controller; there is one (x86_io.c), and Rick Dangerous installs its
           whole EGA palette with AL=02 -- ignored, its grey stone came out
           pink, colour for colour the default 16. */
        {
            uint8_t *attr = x86_vga_attr_regs();
            unsigned bl = cpu_state_ptr->regs[3] & 0xFF;
            unsigned bh = (cpu_state_ptr->regs[3] >> 8) & 0xFF;
            uint32_t lin = cpu_state_ptr->segs[0].base
                         + (cpu_state_ptr->regs[2] & 0xFFFF);
            uint8_t t[17];
            switch (al) {
            case 0x00: attr[bl & 0x1F] = (uint8_t)bh; break;   /* one register */
            case 0x01: attr[0x11] = (uint8_t)bh; break;        /* overscan */
            case 0x02:                                          /* all 16 + overscan */
                if (x86_guest_copy_out(t, lin, 17) == 17) {
                    memcpy(attr, t, 16);
                    attr[0x11] = t[16];
                }
                break;
            case 0x03:                                          /* blink / intensity */
                attr[0x10] = (uint8_t)((attr[0x10] & ~0x08u) | ((bl & 1u) << 3));
                break;
            case 0x07:                                          /* read one */
            case 0x08:                                          /* read overscan */
                bh = attr[al == 0x07 ? (bl & 0x1F) : 0x11];
                cpu_state_ptr->regs[3] = (cpu_state_ptr->regs[3] & 0xFFFF00FFu)
                                       | (bh << 8);
                break;
            case 0x09:                                          /* read all */
                memcpy(t, attr, 16);
                t[16] = attr[0x11];
                (void)x86_guest_copy_in(lin, t, 17);
                break;
            }
            /* Setting one ends with the BIOS's `OUT 3C0h,20h`, and that turns the
               screen on (DOSBox-X's int10_pal.cpp). */
            if (al <= 0x03)
                x86_vga_screen_off(2u, 0);
        }
        return 1;
    }
    /*
     * The EGA/VGA detection cascade. Neither of these exists on a CGA BIOS,
     * where the vector simply IRETs -- and answering them that way is not
     * pedantry, it is the difference between a program deciding "no EGA" and a
     * program walking off a pointer. Leaving AH=12h unanswered is what stopped
     * TOPBENCH one second into its run: its detection unit called it, got no
     * answer, kept whatever ES:DI it had, read through it and took a memory
     * fault on an unmapped page. Exactly the shape AH=11h above was fixed for.
     */
    case 0x12: {
        unsigned bl = cpu_state_ptr->regs[3] & 0xFF;
        if (bl == 0x32) {
            /* Video addressing enable/disable. There is nothing to disable --
               our VRAM is plain mapped RAM -- but the call is a plain "did you
               hear me" and AL=12h is the acknowledgement. Silence here is the
               TOPBENCH AH=43h shape: a call in the MIDDLE of a sequence that
               goes unanswered is indistinguishable from broken hardware. */
            x86_set_al(0x12);
            return 1;
        }
        /* AH=12h/BL=10h asks for EGA configuration: BH=0 colour, BL=3
           (256 KB), CH=0 feature bits, CL=9 switches (EGA, enhanced colour).
         *
         * This used to return BL UNCHANGED -- "no EGA" -- because 0Dh did not
         * render then and Keen 4, told EGA, ran on against a black screen.
         * The planar modes render now, and the silence became the wall
         * instead: QuickBASIC's SCREEN 9 asks only this, and Sokoban 94 died
         * with "Illegal function call". Titles that ask AX=1A00 first are told
         * VGA there and never get here.
         */
        if (bl == 0x10) {
            cpu_state_ptr->regs[3] = (cpu_state_ptr->regs[3] & 0xFFFF0000u) | 0x0003u;
            cpu_state_ptr->regs[1] = (cpu_state_ptr->regs[1] & 0xFFFF0000u) | 0x0009u;
            return 1;
        }
        /* The VGA switches (scan lines 30h, palette loading 31h, grey
           summing 33h, cursor emulation 34h, display switch 35h, screen
           on/off 36h): AL=12h is "function supported". Two change what we draw:
           31h, with AL=1 a mode set leaves the DAC as it is; and 36h. */
        if (bl == 0x31)                 /* x86_video_set_mode() reads it */
            bda_w8(BDA + 0x89, (uint8_t)((bda_r8(BDA + 0x89) & ~8u)
                                         | (cpu_state_ptr->regs[0] & 1u) << 3));
        if (bl == 0x36)
            x86_vga_screen_off(1u, cpu_state_ptr->regs[0] & 1u);
        if (bl >= 0x30 && bl <= 0x36)
            x86_set_al(0x12);
        return 1;
    }
    case 0x1A:
        /*
         * AH=1Ah is VGA's display-combination call: AL=1Ah back means "this
         * BIOS has the call", BL is the active display's code and BH the
         * alternate's. 08h is "VGA with an analogue colour monitor".
         *
         * This used to answer AL=0 ("no such call"), on the argument that VGA
         * is a strict superset of EGA and a program told VGA is free to ask
         * for planar 0Dh/0Eh/10h/12h, which x86_video refuses. **That argument
         * was written against a claim -- "Wolf3D never calls AH=1Ah at all" --
         * that the measurement does not support, and the silence cost the
         * whole title.** Wolf3D's VW_VideoID (linear 0x1E146) runs four
         * detectors in order: AX=1A00 first, then AH=12h/BL=10h for EGA, then
         * a CRTC write/read-back on 0x3D4 for CGA, then 0x3B4 for MDA. With
         * AL=0 the first two fall through, the third succeeds, videocard comes
         * out 2 (CGAcard), and VW_Startup calls
         * Quit("Improper video card!  If you really have a VGA card...").
         *
         * Quit() then tries to display its error screen through
         * CA_CacheGrChunk on a grhandle that CA_Startup -- which runs AFTER
         * VW_Startup and therefore never ran at all -- had not opened, so the
         * seeks land on handle 0 and the guest eventually derails. Every
         * downstream symptom recorded in STATUS.md (page file never opened,
         * SoundMode stuck at 0, INT 08h/09h never hooked, the 81 identical
         * AH=42h seeks) is that one byte, and none of them is a defect where
         * it was looked for.
         *
         * The planar risk is real and is NOT closed by this: a VGA-only title
         * that asks for mode 10h still gets refused. But a refusal is logged
         * (x86_video_mode_log tag 5) and leaves the previous mode up, whereas
         * "improper video card" is a hard stop for every 256-colour title on
         * a machine that has a pixel-exact mode 13h and a real 256-entry DAC.
         * Answering is strictly the better trade, and it is also the truthful
         * one: we DO have the DAC and 13h that AL=1Ah/BL=08h describes.
         *
         * AH=12h/BL=10h is deliberately left alone -- see the comment above.
         *
         * CORRECTION, measured at this commit: the sentence that stood here --
         * "Commander Keen 4 is EGA-only and still stops at that gate" -- was a
         * PREDICTION and it is false. Keen never needs AH=12h. It takes AL=1Ah
         * here, asks for mode 0Dh (x86_video_mode_log tag 5, aux 0x0D), and
         * then runs forever against a BLANK screen: screenshot.py --attr goes
         * from the 8-attribute startup banner to one attribute over all 2000
         * cells, 0 non-zero pixels. Rebuilding with x86_set_al(0x00) below
         * restores the banner exactly, so this line is the whole cause.
         * The trade is still the right one -- Wolf3D hard-stops without it --
         * but it is a trade, not a free win, and mode 0Dh is what pays it off.
         * See docs/13_title_status.md.
         */
        x86_set_al(0x1A);
        /* BX must be written, both halves. A BIOS that answers AL=1Ah and
           leaves BX alone has just told the caller its display type is
           whatever junk was in BX, and VW_VideoID indexes a 16-entry table
           with it. */
        cpu_state_ptr->regs[3] = (cpu_state_ptr->regs[3] & 0xFFFF0000u) | 0x0008u;
        return 1;
    case 0x1B: {
        /*
         * VGA functionality/state: a 64-byte table at ES:DI, AL=1Bh back.
         * QuickBASIC's SCREEN 12 asks this and nothing else about VGA; with no
         * answer it said "Illegal function call" (Sokoban 94). The first dword
         * points at the static table x86_bios_rom_install planted at
         * F000:FF00, whose mode bitmap is what a caller actually checks.
         */
        if ((cpu_state_ptr->regs[3] & 0xFFFFu) != 0)
            return 1;                       /* BX=0 is the only defined form */
        uint32_t t = cpu_state_ptr->segs[0].base + (cpu_state_ptr->regs[7] & 0xFFFFu);
        uint8_t m = x86_video_mode();
        uint16_t colors; uint8_t scan, rows = 25;
        if (m == 0x13)                       { colors = 256; scan = 0; }
        else if (m == 0x04 || m == 0x05)     { colors = 4;   scan = 0; }
        else if (m == 0x06 || m == 0x11)     { colors = 2;   scan = m == 0x11 ? 3 : 0; }
        else if (m == 0x0D || m == 0x0E)     { colors = 16;  scan = 0; }
        else if (m == 0x0F)                  { colors = 2;   scan = 1; }
        else if (m == 0x10)                  { colors = 16;  scan = 1; }
        else if (m == 0x12)                  { colors = 16;  scan = 3; rows = 30; }
        else                                 { colors = 16;  scan = 2; }
        for (unsigned i = 0; i < 64; i++)
            bda_w8(t + i, 0);
        bda_w16(t + 0x00, 0xFF00);           /* static table: F000:FF00 */
        bda_w16(t + 0x02, 0xF000);
        bda_w8(t + 0x04, m);
        bda_w16(t + 0x05, (uint16_t)x86_video_text_cols());
        bda_w16(t + 0x07, bda_r16(BDA + 0x4C));
        bda_w16(t + 0x09, bda_r16(BDA + 0x4E));
        bda_w16(t + 0x0B, x86_video_get_cursor());
        bda_w16(t + 0x1B, 0x0607);           /* cursor shape */
        bda_w8(t + 0x1D, bda_r8(BDA + 0x62));
        bda_w16(t + 0x1E, 0x3D4);
        bda_w8(t + 0x22, rows);
        bda_w16(t + 0x23, scan == 1 ? 14 : 16);
        bda_w8(t + 0x25, 0x08);              /* VGA, colour analogue */
        bda_w16(t + 0x27, colors);
        bda_w8(t + 0x29, m <= 3 ? 8 : 1);    /* pages */
        bda_w8(t + 0x2A, scan);
        bda_w8(t + 0x31, 3);                 /* 256 KB */
        x86_set_al(0x1B);
        return 1;
    }
    default: {
        /* The rare ones are the VBIOS module (mods/vbios.c). */
        int mr = x86_mod_call(0x10, func, cpu_state_ptr->regs[0] & 0xFFu);
        if (mr >= 0)
            return mr;
        if (func == 0x4F)
            x86_need = X86_NEED_VESA;
        x86_hle_unhandled_vector = 0x10;
        x86_hle_unhandled_func = func;
        return 0;
    }
    }
}


/* --------------------------------------------------------------------------
 * INT 16h. Reads the same ring our INT 09h handler fills, so a game that
 * installs its own INT 09h and never calls INT 16h is unaffected by any of
 * this.
 */
/* The keyboard ring, for the DOS layer. INT 21h's console input functions read
   the same buffer INT 16h does -- on a real machine DOS goes through the BIOS,
   and a program that mixes the two must see one queue, not two. */

int x86_kb_get(uint16_t *key)  { return kb_pop(key); }
int x86_kb_peek(uint16_t *key) { return kb_peek(key); }

/* AH=00h/01h ARE THE 84-KEY KEYBOARD'S: a grey key reads as the keypad's (E0 in AL
   goes), and what that keyboard did not have, F11 and F12, is thrown away. */
static uint16_t kb_old(uint16_t k)
{
    const unsigned hi = k >> 8, lo = k & 0xFFu;
    if (hi == 0xE0u)
        return (uint16_t)((lo == 0x0Du || lo == 0x0Au ? 0x1C00u : 0x3500u) | lo);
    return hi && (lo == 0xE0u || lo == 0xF0u) ? (uint16_t)(k & 0xFF00u) : k;
}
static void kb_old_only(void)
{
    uint16_t k;
    while (kb_peek(&k) && (k >> 8) > 0x84u && (k >> 8) != 0xE0u)
        kb_pop(&k);
}

int x86_bios_keyboard(uint8_t func)
{
    uint16_t key;
    x86_bios_int16_calls++;
    switch (func) {
    case 0x00:                      /* wait for a key */
        kb_old_only();
        /* fall through */
    case 0x10:
        if (kb_pop(&key)) {
            if (!func)
                key = kb_old(key);
            x86_set_ax(key);
            return 1;
        }
        /* Nothing buffered. Rewind so the INT re-executes on the next slice
           rather than returning a key that does not exist -- blocking here
           would stop the frame loop and with it the input that would satisfy
           it. */
        return 2;
    case 0x01:                      /* peek */
    case 0x11:
        /* The real handler's first instruction is STI, so a program that
           polls with interrupts OFF still gets its keys: the keyboard IRQ is
           taken inside the BIOS. La Abadia del Crimen's loader does CLI as its
           first instruction and then spins on AH=01h for F1/F2 -- 14 million
           polls and an empty buffer (console, 2026-12-04). IF is set for the
           stub's own IRET, which then restores the caller's; the wait
           (AH=00h) has always done the same through hle_retry(). */
        cpu_state_ptr->eflags |= 0x200u;
        if (func == 0x01)
            kb_old_only();
        if (kb_peek(&key)) {
            if (func == 0x01)
                key = kb_old(key);
            x86_set_ax(key);
            x86_hle_set_zf(0);
        } else {
            x86_hle_set_zf(1);
        }
        return 1;
    case 0x02:                      /* shift flags */
        /* The real state, not a hardcoded 0. A program that asks whether Shift
           is down and is always told "no" cannot be given a shifted key by any
           amount of correctness elsewhere. */
        x86_set_al(bda_r8(BDA + 0x17));
        return 1;
    case 0x12:                      /* extended shift flags */
        /* AL is the same byte AH=02 returns; AH is the extended set at
           0040:0018, which we keep at zero because we model no right-Alt or
           right-Ctrl distinction. Answering the call matters more than the
           extended half: a program that gets no answer keeps its own AX. */
        x86_set_al(bda_r8(BDA + 0x17));
        x86_set_ah(bda_r8(BDA + 0x18));
        return 1;
    case 0x03:                      /* set typematic rate */
        /* Nothing to model -- key repeat here comes from the host's own input
           layer, not from an 8042 that we could reprogram. Accepted rather
           than left unanswered: a startup sequence that sets the repeat rate
           and is told "unknown function" is the TOPBENCH AH=43h shape. */
        return 1;
    case 0x05:                      /* push a keystroke into the ring */
        /* CH = scancode, CL = ASCII. AL = 0 on success, 1 if the ring is full;
           this is how a program injects its own keys, and an on-screen
           keyboard in the guest's own software would use it. */
        {
            uint32_t before = x86_kb_pushes;
            x86_kb_push((uint8_t)((cpu_state_ptr->regs[1] >> 8) & 0xFF),
                        (uint8_t)(cpu_state_ptr->regs[1] & 0xFF));
            x86_set_al(x86_kb_pushes != before ? 0 : 1);
        }
        return 1;
    default:
        x86_hle_unhandled_vector = 0x16;
        x86_hle_unhandled_func = func;
        return 0;
    }
}

/* --------------------------------------------------------------------------
 * INT 11h / INT 12h / INT 15h -- what machine is this?
 *
 * All three used to reach the bare IRET stub, and that is a far worse answer
 * than "absent". An IRET does not clear a register: the guest gets its OWN
 * value back and believes it. Measured on the pre-fix core with guest code
 * that poisons AX first (tests/test_sysinfo.py): INT 11h answered 0xFFFF --
 * every device on the machine present at once, including a coprocessor we do
 * not have -- INT 12h answered 65,535 KB of conventional memory, and INT 15h
 * AH=88h answered 34,816 KB of extended memory WITH CF SET. A program sizing
 * its heap off those numbers is not degraded, it is lied to, and nothing on
 * the host moves to say so.
 */
int x86_bios_equipment(void)
{
    /* From the BDA, not from the constant: a guest may write 0040:0010 itself
       (a driver announcing a serial port does exactly that) and INT 11h must
       then report what the machine now claims, which is what a real BIOS does
       -- its INT 11h is literally `MOV AX,[0040:0010]`. */
    x86_set_ax(bda_r16(BDA_EQUIP));
    return 1;
}

int x86_bios_memsize(void)
{
    x86_set_ax(bda_r16(BDA_MEMSIZE));
    return 1;
}

/*
 * INT 15h AH=89h -- the AT BIOS switches the caller to protected mode.
 *
 * FrontLine Design's SETSOUND.EXE (Pinball Fantasies Deluxe, F3) calls it and
 * does NOT check CF: it goes straight on to load its own selectors, LIDT, LLDT
 * and LTR. Refused (CF=1, AH=86h, as it was), it ran those in real mode, the
 * LLDT walked a GDT that was never loaded, and the guest stopped on a #GP
 * (exit 13, error 0x8964) a few instructions after the INT.
 *
 * ES:SI points at the caller's eight-entry GDT: +08h the descriptor of the GDT
 * itself, +10h the IDT's, then DS (18h), ES (20h), SS (28h) and CS (30h). BH
 * and BL are the master and slave PIC bases, and they ARE applied: SETSOUND
 * moves the master off 08h, and leaving IRQ 0 there hands its first timer
 * tick to its double-fault handler. IF is clear on return, as on a real BIOS. On
 * return CS:IP is 30h:(the caller's IP from the IRET frame, which is
 * dropped), AX=0 and every flag is clear. The same as DOSBox's
 * (src/ints/bios.cpp, case 0x89).
 */
void x86_pic_set_bases(uint8_t master, uint8_t slave);

__attribute__((cold)) static int bios_pm_switch(void)
{
    X86CPUState *c = cpu_state_ptr;
    uint32_t t = c->segs[X86_CPU_SEG_ES].base + (c->regs[6] & 0xFFFFu);
    uint32_t sp = c->regs[4] & 0xFFFFu;
    const uint8_t *g = x86_guest_ptr(t + 0x08u, 6), *i = x86_guest_ptr(t + 0x10u, 6);
    const uint8_t *r = x86_guest_ptr(c->segs[X86_CPU_SEG_SS].base + sp, 2);
    if (!g || !i || !r) {
        x86_set_ah(0x86);
        x86_hle_set_cf(1);
        return 1;
    }
    uint32_t ret = (uint32_t)r[0] | ((uint32_t)r[1] << 8);
    c->gdt_limit = (uint32_t)g[0] | ((uint32_t)g[1] << 8);
    c->gdt_base = (uint32_t)g[2] | ((uint32_t)g[3] << 8) | ((uint32_t)g[4] << 16);
    c->idtr_limit = (uint16_t)(i[0] | (i[1] << 8));
    c->idtr_base = (uint32_t)i[2] | ((uint32_t)i[3] << 8) | ((uint32_t)i[4] << 16);
    c->regs[4] = (c->regs[4] & 0xFFFF0000u) | ((sp + 6u) & 0xFFFFu);
    c->cr0 |= 1u;
    c->cpl = 0;
    x86_pic_set_bases((uint8_t)(c->regs[3] >> 8), (uint8_t)c->regs[3]);
    if (x86_pmode_load_seg(c, X86_CPU_SEG_DS, 0x18u) != 0
        || x86_pmode_load_seg(c, X86_CPU_SEG_ES, 0x20u) != 0
        || x86_pmode_load_seg(c, X86_CPU_SEG_SS, 0x28u) != 0
        || x86_pmode_load_seg(c, X86_CPU_SEG_CS, 0x30u) != 0) {
        /* A bad table: the fault is recorded in pmode_excp and the guest
           stops on it, which is louder than a silent real-mode return. */
        c->exit_reason = X86_EXIT_GPF;
        c->exit_info = c->pmode_err;
    }
    c->eip = ret;
    c->eflags = 0x0002u;
    c->regs[0] &= 0xFFFF0000u;
    x86_pmode_sync_mode(c);
    return 1;
}

int x86_bios_system(uint8_t func)
{
    switch (func) {
    case 0x24: {                    /* A20 gate: off, on, which, how */
        const unsigned al = cpu_state_ptr->regs[0] & 0xFFu;
        if (al > 3u) { x86_set_ah(0x86); x86_hle_set_cf(1); return 1; }
        if (al < 2u)
            x86_port_write(0x92, (x86_port_read(0x92, 1) & 0xFCu) | al << 1, 1);
        x86_set_ax(al == 2u ? (x86_port_read(0x92, 1) >> 1) & 1u : 0);
        if (al == 3u)
            x86_set_bx(3);
        x86_hle_set_cf(0);
        return 1;
    }
    case 0x88:                      /* extended memory size in KB */
        /* Zero, reported successfully. CF must be CLEARED explicitly -- the
           caller's CF arrives on the IRET frame untouched otherwise, and a
           program that sets CF before the call (many do, precisely so an
           unimplemented BIOS shows up as a failure) reads our honest zero as
           an error and falls back to code we would rather it did not run. */
        x86_set_ax(EXT_MEM_KB);
        x86_hle_set_cf(0);
        return 1;
    case 0x86: {                    /* wait CX:DX microseconds */
        /* A SHORT ONE is a jump of the guest clock (x86_pit_advance_us): Monkey Island
           (VGA) times its AdLib detection with three of 976 us. A LONG one is a wait,
           with the timer, the music and the picture going on: mods/sys15.c. */
        const uint32_t us = (cpu_state_ptr->regs[1] & 0xFFFFu) << 16 | (cpu_state_ptr->regs[2] & 0xFFFFu);
        if (us >= 4000u)
            goto rare;
        x86_pit_advance_us(us);
        x86_hle_set_cf(0);
        return 1;
    }
    case 0x89:                      /* switch to protected mode */
        return bios_pm_switch();
    case 0x4F:                      /* keyboard intercept: process the key, AL */
        x86_hle_set_cf(1);          /* here and not in a module: a hook that chains asks at every key */
        return 1;
    case 0x90:                      /* OS hook: device busy */
    case 0x91:                      /* OS hook: device post */
        x86_set_ah(0);
        x86_hle_set_cf(0);
        return 1;
    case 0xE8:                      /* AX=E801h: memory size, two counts */
        if ((cpu_state_ptr->regs[0] & 0xFF) == 0x01) {
            /* AX/CX = KB between 1 and 16 MB, BX/DX = 64 KB blocks above:
               the same memory AH=88h reports, in the other format. */
            x86_set_ax(EXT_MEM_KB); x86_set_cx(EXT_MEM_KB);
            x86_set_bx(0); x86_set_dx(0);
            x86_hle_set_cf(0);
            return 1;
        }
        x86_set_ah(0x86);
        x86_hle_set_cf(1);
        return 1;
    case 0xC0:                      /* get system configuration table */
        cpu_state_ptr->segs[0].sel = 0xF000;
        cpu_state_ptr->segs[0].base = 0xF0000u;
        x86_set_bx(0xFF10);
        x86_set_ah(0);
        x86_hle_set_cf(0);
        return 1;
    case 0x83: {                    /* event wait: bit 7 of ES:BX in CX:DX us */
        const uint32_t off = (cpu_state_ptr->regs[0] & 0xFFu) == 1u ? 0u
                           : cpu_state_ptr->segs[0].base + (cpu_state_ptr->regs[3] & 0xFFFFu);
        const int busy = x86_rtc_wait(off, cpu_state_ptr->regs[1] << 16
                                           | (cpu_state_ptr->regs[2] & 0xFFFFu));
        if (busy)
            x86_set_ah(0x80);
        x86_hle_set_cf(busy != 0);
        return 1;
    }
    case 0x87:                      /* move block to extended memory */
        /* A PC/XT-class BIOS does not have these, and it says so the way the
           interface provides for: CF set, AH=86h. That is an ANSWER. Leaving
           the vector on the bare IRET instead returned the caller's own AH
           with the caller's own CF, which a program reads as success -- and
           for AH=87h "success" means it believes a block it never moved is
           now in extended memory that does not exist. */
        x86_set_ah(0x86);
        x86_hle_set_cf(1);
        return 1;
    default:
    rare:
        /* The rarer ones (joystick 84h, a long wait, 8Ah) are the SYS15 module. */
        {
            const int r = x86_mod_call(0x15, func, cpu_state_ptr->regs[0] & 0xFFu);
            if (r >= 0)
                return r;
        }
        /* Same answer, but counted, so an unknown INT 15h function is visible
           in x86_hle_log rather than silently absorbed. */
        x86_hle_unhandled_vector = 0x15;
        x86_hle_unhandled_func = func;
        x86_set_ah(0x86);
        x86_hle_set_cf(1);
        return 1;
    }
}

/* PORTS 70h/71h, THE CLOCK CHIP. Nothing there reads FFh, and "wait until status A
   bit 7 falls" -- how a program reads the time without tearing -- never ends. The
   time is the BIOS's own tick count; the rest says an AT with no floppy drives. */
uint8_t x86_cmos_index;
uint32_t x86_cmos_read(void)
{
    const uint32_t t = bda_r32(BDA_TICKS), s = (uint32_t)((uint64_t)t * 65536u / 1193182u);
    unsigned v;
    switch (x86_cmos_index & 0x7Fu) {
    case 0x00: v = s % 60u; break;
    case 0x02: v = s / 60u % 60u; break;
    case 0x04: v = s / 3600u % 24u; break;
    case 0x06: v = 2; break;
    case 0x07: case 0x08: v = 1; break;
    case 0x09: v = 90; break;
    case 0x32: v = 19; break;
    case 0x0A: case 0x0C: return x86_rtc_status(x86_cmos_index & 0x7Fu);
    case 0x0B: return x86_rtc_b;                /* 24 hours, BCD */
    case 0x0D: return 0x80;                     /* its battery is good */
    case 0x14: return bda_r8(BDA_EQUIP);
    case 0x15: return 0x80;                     /* 640 KB */
    case 0x16: return 0x02;
    /* The setup's checksum. A copy protection keeps it as the name of the machine
       its word was typed on (Pinball Fantasies, in INTRO.MOD), and every one typed
       on this machine was typed while these ports read FFh. */
    case 0x2E: case 0x2F: return 0xFF;
    default:   return 0;
    }
    return v / 10u << 4 | v % 10u;
}

/* --------------------------------------------------------------------------
 * INT 1Ah
 */
int x86_bios_time(uint8_t func)
{
    switch (func) {
    case 0x00: {                    /* read tick count */
        uint32_t t = bda_r32(BDA_TICKS);
        x86_set_cx((uint16_t)(t >> 16));
        x86_set_dx((uint16_t)t);
        x86_set_al(0);
        return 1;
    }
    case 0x01:                      /* set tick count */
        bda_w32(BDA_TICKS, ((uint32_t)(cpu_state_ptr->regs[1] & 0xFFFF) << 16)
                           | (cpu_state_ptr->regs[2] & 0xFFFF));
        return 1;
    case 0x02: {                    /* read RTC time, BCD */
        /* The same clock INT 21h AH=2Ch reads: the BIOS ticks plus noon. */
        uint32_t s = bda_r32(BDA_TICKS) * 1099u / 20000u + 12u * 3600u;
        uint32_t h = (s / 3600u) % 24u, m = (s / 60u) % 60u, sec = s % 60u;
        x86_set_cx((uint16_t)((((h / 10u) << 4 | h % 10u) << 8) | ((m / 10u) << 4 | m % 10u)));
        x86_set_dx((uint16_t)((((sec / 10u) << 4 | sec % 10u) << 8)));
        x86_hle_set_cf(0);
        return 1;
    }
    case 0x04:                      /* read RTC date, BCD */
        /* 1990-01-01, the date INT 21h AH=2Ah reports. The CENTURY is what
           matters: Borland's DPMI16BI (Jazz Jackrabbit) reads CH, and when it
           is neither 19h nor 20h and AH=12h does not fail, it decides the
           machine is a NEC PC-98, takes its extended memory from 0040:0001
           and dies with "DPMI error (400A): insufficient extended memory". */
        x86_set_cx(0x1990);
        x86_set_dx(0x0101);
        x86_hle_set_cf(0);
        return 1;
    case 0x03:                      /* set RTC time */
    case 0x05:                      /* set RTC date */
        x86_hle_set_cf(0);
        return 1;
    default:
        /* An AT BIOS answers a function it lacks with CF set. The bare IRET
           returned the caller's own CF -- and DPMI16BI clears CF before its
           AH=12h probe precisely to read "no failure" as "this is a PC-98". */
        x86_hle_unhandled_vector = 0x1A;
        x86_hle_unhandled_func = func;
        x86_hle_set_cf(1);
        return 1;
    }
}
