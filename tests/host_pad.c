/*
 * Host harness for x86_pad.c (per-title [gamepad] mapping + typematic repeat)
 * and for x86_cfg.c leaving that section alone. Runner: tests/test_pad.py.
 * No target: both files are freestanding.
 */
#include <stdio.h>
#include <string.h>
#include "x86_pad.h"
#include "x86_cfg.h"

uint8_t x86_joy;                /* x86_io.c's */

static int checks, failures;
static void check(int ok, const char *what)
{
    checks++;
    if (!ok) { failures++; printf("FAIL: %s\n", what); }
}

static uint8_t emitted[256];
static unsigned n_emitted;
static void emit(uint8_t sc) { if (n_emitted < sizeof emitted) emitted[n_emitted++] = sc; }

static const uint8_t defaults[X86_PAD_BUTTONS] = { 0x48, 0x50, 0x4B, 0x4D, 0x39, 0x1C, 0x00, 0x01, 0x15, 0x31 };

static void parse(const char *txt, x86_pad_result_t *r)
{
    x86_pad_defaults(defaults);
    x86_pad_parse((const unsigned char *)txt, (unsigned long)strlen(txt), r);
}

int main(void)
{
    x86_pad_result_t r;

    /* no [gamepad] section: the compiled-in table, untouched */
    parse("[cpu]\ncycles = 3000\na = shift\n", &r);
    check(r.applied == 0 && r.bad == 0, "keys outside [gamepad] are not this module's");
    check(x86_pad_keys[4][0] == 0x39 && x86_pad_keys[4][1] == 0, "default A stays Space");

    /* bindings, combos, aliases, none, comments, CRLF, case */
    parse("; title\r\n[GamePad]\r\nA = Shift   ; grab\r\nb=ctrl+alt+del\r\ntime : n\r\n"
          "select = none\r\narriba = q\r\nx = f5\r\n", &r);
    check(r.applied == 6 && r.bad == 0, "six bindings applied, none refused");
    check(x86_pad_keys[4][0] == 0x2A && x86_pad_keys[4][1] == 0, "a = shift");
    check(x86_pad_keys[5][0] == 0x1D && x86_pad_keys[5][1] == 0x38 && x86_pad_keys[5][2] == (X86_PAD_EXT | 0x53), "b = ctrl+alt+del (del is a grey key)");
    check(x86_pad_keys[7][0] == 0x31, "time = n (':' separator)");
    check(x86_pad_keys[9][0] == 0, "select = none unbinds");
    check(x86_pad_keys[0][0] == 0x10, "arriba (Spanish alias) = q");
    check(x86_pad_keys[8][0] == 0x3F, "x (alias of start) = f5");
    check(x86_pad_keys[1][0] == 0x50, "an unnamed button keeps its default");

    /* refusals: unknown key, unknown button, four keys, and GAME */
    parse("[gamepad]\na = banana\nwheel = space\nb = a+b+c+d\ngame = esc\nup = w\n", &r);
    check(r.applied == 1 && r.bad == 4, "four refusals, the good line still applies");
    check(x86_pad_keys[4][0] == 0x39, "a bad value keeps the default");
    check(x86_pad_keys[X86_PAD_GAME][0] == 0, "game is refused: the OSK door cannot be rebound");
    check(x86_pad_keys[0][0] == 0x11, "up = w after the refusals");

    /* a later section ends [gamepad] */
    parse("[gamepad]\na = z\n[dos]\nb = x\n", &r);
    check(x86_pad_keys[4][0] == 0x2C && x86_pad_keys[5][0] == 0x1C, "[gamepad] ends at the next header");

    /* press / release order for a combo */
    parse("[gamepad]\ntime = break\nselect = Break\n", &r);
    check(x86_pad_keys[7][0] == 0x46 && x86_pad_keys[7][1] == 0 && x86_pad_keys[9][0] == 0x46, "break = 46h, bare");

    parse("[gamepad]\nb = ctrl+c\n", &r);
    n_emitted = 0;
    x86_pad_button(5, 1, emit);
    x86_pad_button(5, 0, emit);
    check(n_emitted == 4 && emitted[0] == 0x1D && emitted[1] == 0x2E && emitted[2] == 0xAE && emitted[3] == 0x9D,
          "combo pressed in order, released in reverse");
    n_emitted = 0;
    x86_pad_button(X86_PAD_GAME, 1, emit);
    check(n_emitted == 0, "an unbound button emits nothing");

    /* the grey keys carry E0 on make and on break; the numeric pad does not */
    parse("[gamepad]\ndown = down\nup = kp8\n", &r);
    n_emitted = 0;
    x86_pad_button(1, 1, emit);
    x86_pad_button(1, 0, emit);
    x86_pad_button(0, 1, emit);
    x86_pad_button(0, 0, emit);
    check(n_emitted == 6 && emitted[0] == 0xE0 && emitted[1] == 0x50 && emitted[2] == 0xE0 && emitted[3] == 0xD0
          && emitted[4] == 0x48 && emitted[5] == 0xC8,
          "down arrow is E0 50 / E0 D0; kp8 is a bare 48 / C8");

    /* typematic repeat: nothing before 500 ms, then every 50 ms, last key only */
    parse("[gamepad]\nb = ctrl+c\na = shift\n", &r);
    n_emitted = 0;
    {
        unsigned t;
        for (t = 0; t <= 1000; t += 10)
            x86_pad_repeat((1u << 5) | (1u << 4), 10000 + t, emit);
    }
    check(n_emitted == 11, "held 1 s: repeats at 500..1000 ms every 50 ms");
    {
        unsigned i, only_c = 1;
        for (i = 0; i < n_emitted; i++) if (emitted[i] != 0x2E) only_c = 0;
        check(only_c, "only the combo's last key repeats; a held modifier never does");
    }
    n_emitted = 0;
    x86_pad_repeat(0, 20000, emit);
    x86_pad_repeat(1u << 5, 20010, emit);
    x86_pad_repeat(1u << 5, 20300, emit);
    check(n_emitted == 0, "a release resets the delay");
    parse("[gamepad]\nrepeat = off\n", &r);
    n_emitted = 0;
    x86_pad_repeat(1u << 0, 0, emit);
    x86_pad_repeat(1u << 0, 2000, emit);
    check(r.applied == 1 && n_emitted == 0, "repeat = off");

    /* TAPS: "up up" is Up pressed, let go, and pressed again to stay */
    parse("[gamepad]\nup = up\nselect = up up\na = ctrl + c\nb = up+up x\nstart = a b c d\n", &r);
    check(r.applied == 3 && r.bad == 2, "taps and a spaced combo apply; '+' with a space key, and four taps, are refused");
    {
#define T(cond, what) check(cond, what)
        static const uint8_t two[] = { 0xE0, 0x48, 0xE0, 0xC8, 0xE0, 0x48 };
        unsigned t;
        n_emitted = 0;
        x86_pad_repeat(0, 40000, emit);
        x86_pad_repeat(1u << 9, 40010, emit);
        x86_pad_button(9, 1, emit);
        T(n_emitted == 2, "taps: the first press goes out at once");
        for (t = 40026; t < 40480; t += 16) x86_pad_repeat(1u << 9, t, emit);
        T(n_emitted == 6 && !memcmp(emitted, two, 6), "taps: make, break, make -- and nothing more while it is held");
        n_emitted = 0;
        x86_pad_repeat(0, 40490, emit);
        x86_pad_button(9, 0, emit);
        T(n_emitted == 2 && emitted[1] == 0xC8, "taps: letting go is the last key's break");
        for (t = 40500; t < 41000; t += 16) x86_pad_repeat(0, t, emit);
        T(n_emitted == 2, "taps: nothing after it");

        /* let go early: in the first tap, and in the gap after it */
        n_emitted = 0;
        x86_pad_repeat(1u << 9, 42000, emit); x86_pad_button(9, 1, emit);
        x86_pad_repeat(1u << 9, 42016, emit); x86_pad_repeat(0, 42032, emit); x86_pad_button(9, 0, emit);
        for (t = 42048; t < 42600; t += 16) x86_pad_repeat(0, t, emit);
        T(n_emitted == 4 && emitted[3] == 0xC8, "taps: cut in the first one, one make and one break");
        n_emitted = 0;
        x86_pad_repeat(1u << 9, 43000, emit); x86_pad_button(9, 1, emit);
        for (t = 43016; t < 43170; t += 16) x86_pad_repeat(1u << 9, t, emit);
        x86_pad_repeat(0, 43170, emit); x86_pad_button(9, 0, emit);
        for (t = 43186; t < 43700; t += 16) x86_pad_repeat(0, t, emit);
        T(n_emitted == 4 && emitted[3] == 0xC8, "taps: cut in the gap, no second break and no second make");

        /* walking on the d-pad, SELECT to run, and back to walking */
        n_emitted = 0;
        x86_pad_repeat(1u << 0, 44000, emit); x86_pad_button(0, 1, emit);
        x86_pad_repeat((1u << 0) | (1u << 9), 44100, emit); x86_pad_button(9, 1, emit);
        T(n_emitted == 6 && emitted[3] == 0xC8 && emitted[5] == 0x48, "taps: a key the d-pad holds is let go first, so the tap is an edge");
        for (t = 44116; t < 44560; t += 16) x86_pad_repeat((1u << 0) | (1u << 9), t, emit);
        T(n_emitted == 10 && emitted[7] == 0xC8 && emitted[9] == 0x48, "taps: then the break and the second make");
        n_emitted = 0;
        x86_pad_repeat(1u << 0, 44570, emit); x86_pad_button(9, 0, emit);
        T(n_emitted == 4 && emitted[1] == 0xC8 && emitted[3] == 0x48, "taps: SELECT let go, the d-pad's Up is pressed again");
        n_emitted = 0;
        x86_pad_repeat((1u << 0) | (1u << 9), 45000, emit); x86_pad_button(9, 1, emit);
        for (t = 45016; t < 45460; t += 16) x86_pad_repeat((1u << 0) | (1u << 9), t, emit);
        n_emitted = 0;
        x86_pad_repeat(1u << 9, 45470, emit); x86_pad_button(0, 0, emit);
        T(n_emitted == 0, "taps: the d-pad let go first, SELECT still holds the key");
        x86_pad_repeat(0, 45480, emit); x86_pad_button(9, 0, emit);
        T(n_emitted == 2 && emitted[1] == 0xC8, "taps: and it ends with SELECT");

        /* the on-screen keyboard opens: every held button is let go in order,
           with the holds of the frame before -- nothing may stay down */
        x86_pad_repeat((1u << 0) | (1u << 9), 46000, emit); x86_pad_button(0, 1, emit); x86_pad_button(9, 1, emit);
        for (t = 46016; t < 46460; t += 16) x86_pad_repeat((1u << 0) | (1u << 9), t, emit);
        n_emitted = 0;
        x86_pad_button(0, 0, emit); x86_pad_button(9, 0, emit); x86_pad_repeat(0, 0, emit);
        T(n_emitted == 2 && emitted[1] == 0xC8, "taps: the on-screen keyboard's door leaves no key down");
#undef T
    }

    /* mouse = on: A/B default to the clicks, an explicit binding wins, the
       d-pad emits nothing (it is the pointer), and a held click never repeats */
    parse("[gamepad]\nmouse = on\n", &r);
    check(r.applied == 1 && x86_pad_mouse_on, "mouse = on is applied");
    check(x86_pad_keys[4][0] == X86_PAD_CLICK_L && x86_pad_keys[5][0] == X86_PAD_CLICK_R,
          "mouse = on: A = left click, B = right click by default");
    parse("[gamepad]\nb = esc\nraton = si\ntime = clic\n", &r);
    check(r.applied == 3 && r.bad == 0, "raton alias, clic alias");
    check(x86_pad_keys[5][0] == 0x01 && x86_pad_keys[4][0] == X86_PAD_CLICK_L
          && x86_pad_keys[7][0] == X86_PAD_CLICK_L,
          "an explicit B keeps its key; TIME bound to the left click");
    n_emitted = 0;
    x86_pad_button(0, 1, emit);
    x86_pad_button(0, 0, emit);
    check(n_emitted == 0, "mouse = on: a direction emits no key");
    x86_pad_button(4, 1, emit);
    x86_pad_button(4, 0, emit);
    check(n_emitted == 2 && emitted[0] == X86_PAD_CLICK_L && emitted[1] == (X86_PAD_CLICK_L | 0x80),
          "a click travels the key path, make then break");
    n_emitted = 0;
    {
        unsigned t;
        for (t = 0; t <= 1000; t += 10)
            x86_pad_repeat((1u << 4) | (1u << 0), 30000 + t, emit);
    }
    check(n_emitted == 0, "neither a held click nor a held direction repeats");
    parse("[gamepad]\nmouse = off\n", &r);
    check(!x86_pad_mouse_on && x86_pad_keys[4][0] == 0x39, "mouse = off: defaults untouched");
    check(!x86_pad_mouse_driver, "mouse = off: no driver");

    /* mouse = on WITH a bound d-pad: the driver is there, the d-pad stays
       keys (the pointer comes from the OSK's mouse mode), A/B keep theirs */
    parse("[gamepad]\nmouse = on\nup = up\ndown = down\nleft = left\nright = right\nb = ctrl\na = space\n", &r);
    check(x86_pad_mouse_driver && !x86_pad_mouse_on, "mouse + bound d-pad: driver on, d-pad not the pointer");
    check(x86_pad_keys[5][0] == 0x1D && x86_pad_keys[4][0] == 0x39, "mouse + bound d-pad: A/B keep their keys");
    n_emitted = 0;
    x86_pad_button(0, 1, emit);
    x86_pad_button(0, 0, emit);
    check(n_emitted == 4, "mouse + bound d-pad: UP sends its grey-key make and break");
    /* mouse = both: the d-pad stays the keys, the driver is there and 2 says that
       src/main.c moves the pointer with the d-pad as well */
    /* joystick = on: the d-pad and B, A are the stick; a binding of the section wins */
    parse("[gamepad]\njoystick = on\ndown = s\ntime = joy2\n", &r);
    check(r.applied == 3 && r.bad == 0 && x86_joy == X86_PAD_JOY_ON, "joystick = on: there is a stick, at rest");
    check(x86_pad_keys[0][0] == X86_PAD_JOY && x86_pad_keys[2][0] == X86_PAD_JOY + 2 && x86_pad_keys[3][0] == X86_PAD_JOY + 3,
          "joystick = on: up, left and right are its directions");
    check(x86_pad_keys[1][0] == 0x1F, "joystick = on: a bound direction keeps its key");
    check(x86_pad_keys[5][0] == X86_PAD_JOY_B1 && x86_pad_keys[4][0] == X86_PAD_JOY_B1 + 1 && x86_pad_keys[7][0] == X86_PAD_JOY_B1 + 1,
          "joystick = on: B is button 1, A button 2, and any button can be one");
    n_emitted = 0;
    x86_pad_button(5, 1, emit); x86_pad_button(5, 0, emit);
    check(n_emitted == 2 && emitted[0] == X86_PAD_JOY_B1 && emitted[1] == (X86_PAD_JOY_B1 | 0x80), "a joystick button: make, then break");
    parse("[gamepad]\nmando = off\na = x\n", &r);
    check(x86_joy == 0 && x86_pad_keys[0][0] == 0x48, "no joystick: the d-pad is keys");
    parse("[gamepad]\nmouse = both\na = click\nb = space\n", &r);
    check(r.applied == 3 && x86_pad_mouse_driver == 2 && !x86_pad_mouse_on, "mouse = both: driver 2, the d-pad is keys");
    n_emitted = 0;
    x86_pad_button(0, 1, emit); x86_pad_button(0, 0, emit);
    check(n_emitted == 2, "mouse = both: UP still sends its key");
    check(x86_pad_keys[4][0] == X86_PAD_CLICK_L && x86_pad_keys[5][0] == 0x39, "mouse = both: A clicks, B is its key");
    parse("[gamepad]\nmouse = on\n", &r);
    check(x86_pad_mouse_driver == 3 && x86_pad_mouse_on, "mouse = on alone: driver and d-pad pointer");

    /* x86_cfg.c skips [gamepad]: its keys are not "unknown" there */
    {
        const char *txt = "[gamepad]\na = shift\nfoo = bar\n[cpu]\ncycles = 3000\n";
        x86_cfg_result_t cr;
        x86_cfg_status_t st = x86_cfg_parse((const unsigned char *)txt, (unsigned long)strlen(txt), &cr);
        check(st == X86_CFG_OK && cr.unknown == 0 && cr.malformed == 0 && cr.applied == 1,
              "x86_cfg leaves [gamepad] to x86_pad and still applies [cpu]");
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
