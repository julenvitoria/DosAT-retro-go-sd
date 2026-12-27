/*
 * THE CPU SPEED ROW OF PAUSE/SET, AGAINST THE .dosset (tests/test_settings.py).
 *
 * The rule lives in src/main.c, which owns the table of speeds, so the runner
 * cuts those functions out of the REAL file into profile_cut.h and they run
 * here over the real x86_settings.c, with a stub for the firmware.
 *
 * v0.5.0 put the rung nearest to the .cfg's `cycles` in the settings table at
 * launch, and changing "Speaker bass" wrote it: `cycles = 2000` was 2500 from
 * the next launch on, for good (Pinball Illusions, 2026-12-27).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "x86_settings.h"

#define X86_UC_TEXT(n)
#define X86_UC_BSS(n)
#define CPU_PROFILE_KEY "Palette"

enum { BASS_OPTION_ID = 1, HISS_OPTION_ID };
typedef struct { char *value; int id; } odroid_dialog_choice_t;
typedef enum { ODROID_DIALOG_INIT, ODROID_DIALOG_PREV, ODROID_DIALOG_NEXT, ODROID_DIALOG_ENTER } odroid_dialog_event_t;
typedef struct {
    int32_t (*odroid_settings_app_int32_get)(const char *, int32_t);
    void (*odroid_settings_app_int32_set)(const char *, int32_t);
} gw_firmware_abi_t;

static int32_t app_store;
static int32_t app_get(const char *k, int32_t d) { (void)k; (void)d; return app_store; }
static void app_set(const char *k, int32_t v) { (void)k; app_store = v; }
static const gw_firmware_abi_t abi_stub = { app_get, app_set };
static const gw_firmware_abi_t *gw_firmware_abi(void) { return &abi_stub; }

static uint32_t guest_kips, guest_insn_debt, guest_insn_deficit;
static unsigned char file[X86_SETTINGS_MAX_BYTES];
static unsigned long file_len;
static void settings_save(void)
{
    file_len = x86_settings_save(file, sizeof file);
}
static void cycles_for_init(void) {}

#include "profile_cut.h"

static int fails, checks;
static void ck(long got, long want, const char *what, int arg)
{
    checks++;
    if (got != want) {
        fails++;
        printf("  FAIL %s (%d): got %ld, want %ld\n", what, arg, got, want);
    }
}

/* A launch: the .cfg, then the .dosset, then the speed. */
static void launch(int cycles, int lock, int profile)
{
    x86_settings_base_clear();
    if (cycles) x86_settings_base_set(X86_SET_CPU_CYCLES, cycles);
    if (lock) x86_settings_base_set(X86_SET_VSYNC_LOCK, lock);
    if (profile >= 0) x86_settings_base_set(X86_SET_CPU_PROFILE, profile);
    x86_settings_load(file_len ? file : NULL, file_len);
    cpu_profile_init(&abi_stub);
}
static int ear = BASS_OPTION_ID;
static void press(bool (*row)(odroid_dialog_choice_t *, odroid_dialog_event_t, uint32_t), odroid_dialog_event_t e)
{
    char v[64];
    odroid_dialog_choice_t o = { v, ear };
    row(&o, e, 0);
}
/* 1 = the file names a speed */
static int file_has_speed(void)
{
    if (!file_len) return 0;
    for (unsigned i = 0; i < file[8]; i++)
        if (file[16 + 8 * i] == X86_SET_CPU_PROFILE) return 1;
    return 0;
}
static void fresh(void) { file_len = 0; app_store = 0; x86_settings_reset(); }

int main(void)
{
    static const int locks[] = { 0, 1, 2, 3, 4 };
    static const int rates[] = { 1200, 1800, 2000, 3000 };

    for (ear = BASS_OPTION_ID; ear <= HISS_OPTION_ID; ear++) {
    /* 1. Another row never writes the speed, whatever the .cfg says. */
    for (unsigned l = 0; l < 5; l++)
        for (unsigned r = 0; r < 4; r++) {
            fresh();
            launch(rates[r], locks[l], -1);
            const uint32_t was = guest_kips;
            if (locks[l]) ck((long)was, rates[r], "the .cfg's rate, exactly", rates[r]);
            press(ear_cb, ODROID_DIALOG_NEXT);
            ck(file_len != 0, 1, "an ear row is saved", rates[r]);
            ck(file_has_speed(), 0, "an ear row saves no speed", rates[r]);
            press(ear_cb, ODROID_DIALOG_NEXT);
            ck(file_has_speed(), 0, "nor does putting it back", rates[r]);
            ck(file[8], 0, "and the file is empty again", rates[r]);
            launch(rates[r], locks[l], -1);
            ck((long)guest_kips, (long)was, "same speed at the next launch", rates[r]);
        }
    /* ... nor in a title with no speed of its own, or one that names a rung. */
    fresh(); app_store = 3; launch(0, 0, -1);
    press(ear_cb, ODROID_DIALOG_NEXT);
    ck(file_has_speed(), 0, "no speed in the .cfg", 0);
    fresh(); launch(0, 3, 2);
    press(ear_cb, ODROID_DIALOG_NEXT);
    ck(file_has_speed(), 0, "cpu_profile in the .cfg", 2);
    launch(0, 3, 2);
    ck((long)guest_kips, cpu_profile_kips[2], "cpu_profile in the .cfg, next launch", 2);

    /* 2. A speed chosen by hand is kept, every rung, Max too. */
    for (unsigned l = 0; l < 5; l++)
        for (int n = 1; n <= CPU_PROFILE_COUNT; n++) {
            fresh();
            launch(2000, locks[l], -1);
            for (int i = 0; i < n; i++) press(cpu_profile_cb, ODROID_DIALOG_NEXT);
            const uint32_t chosen = guest_kips;
            const int row = cpu_profile_idx;
            launch(2000, locks[l], -1);
            ck((long)guest_kips, (long)chosen, "a chosen speed survives a launch", row);
            ck(cpu_profile_idx, row, "and the row shows it", row);
            press(ear_cb, ODROID_DIALOG_NEXT);
            launch(2000, locks[l], -1);
            ck((long)guest_kips, (long)chosen, "and survives speaker bass", row);
        }

    /* 3. All the way round the list is the .cfg's own rate again. */
    fresh(); launch(2000, 3, -1);
    for (int i = 0; i < CPU_PROFILE_COUNT; i++) press(cpu_profile_cb, ODROID_DIALOG_PREV);
    ck((long)guest_kips, 2000, "back on its own rung: the exact rate", 0);

    /* 4. A file v0.5.0 spoiled mends itself, and the next save drops the rung. */
    fresh(); launch(2000, 3, -1);
    x86_settings_set(X86_SET_CPU_PROFILE, cpu_profile_from_kips(2000));
    settings_save();
    ck(file_has_speed(), 1, "the spoiled file", 0);
    launch(2000, 3, -1);
    ck((long)guest_kips, 2000, "a file v0.5.0 spoiled", 0);
    press(ear_cb, ODROID_DIALOG_NEXT);
    ck(file_has_speed(), 0, "the next save drops the rung", 0);

    }
    printf("cpu speed row: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
