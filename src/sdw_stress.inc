/*
 * DOES A 4 KB WRITE REACH THE CARD WHOLE? (measurement build, X86_SDW_STRESS=N)
 *
 * Runs once, at the pager's first writeback -- sound and interrupts already
 * going -- on a file of its own (x86test.swp, left behind at 2 MB: delete it).
 * Pages of numbered words are written to random slots and read back, the way
 * the pager does it: a write, then often a read of another page straight
 * after. Two arms in turn, N rounds of SDW_BATCH writes each:
 *   0  stdio's own path, four 1 KB card commands
 *   1  sd_fwrite(), one 4 KB command (what ships) -- on the SPI1 mount only:
 *      anywhere else it is stdio again and both arms match. gwemu never shows
 *      SPI1 (docs/12 §9g): add EXTRA_CFLAGS=-DX86_SD_WRITE4K=2 to test arm 1 there
 * Read sdw_arm:16x8 (writes, reads, bad, bad_again, write and read failures,
 * us, worst us), sdw_log (the first bad pages) and sdw_control, which must be
 * 1: a page that was NOT written has to be noticed, or the test is blind.
 * A word is slot << 22 | generation << 10 | index: a wrong one says whose it is.
 *
 * Console, 2026-12-17: 5,600 pages each way, 0 bad; 11.3 ms against 3.5 ms.
 */
#define SDW_SLOTS 512u
#define SDW_BATCH 16u
#define SDW_ARMS  2u
#define SDW_LOG   24u
typedef struct {
    uint32_t writes, reads, bad, bad_again, wfail, rfail, us, us_worst;
} sdw_arm_t;
volatile sdw_arm_t sdw_arm[SDW_ARMS];
volatile uint32_t sdw_log[SDW_LOG][8];  /* arm, slot, gen, when, first bad word, bad words, found, found after */
volatile uint32_t sdw_logged = 0, sdw_round = 0, sdw_done = 0, sdw_flags = 0, sdw_control = 0;
static uint16_t sdw_gen[SDW_SLOTS];
static uint32_t sdw_src[1024], sdw_dst[1024];
static uint32_t sdw_seed = 0x1234567u;

static uint32_t sdw_rnd(void)
{
    sdw_seed ^= sdw_seed << 13; sdw_seed ^= sdw_seed >> 17; sdw_seed ^= sdw_seed << 5;
    return sdw_seed;
}

static void sdw_check(FILE *f, unsigned arm, uint32_t slot, uint32_t when)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    volatile sdw_arm_t *a = &sdw_arm[arm];
    uint32_t base = slot << 22 | (sdw_gen[slot] & 0xFFFu) << 10, bad = 0, at = 0, was = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t n = 0;
        for (unsigned i = 0; i < 1024; i++) sdw_dst[i] = 0xDEADBEEFu;
        if (abi->fseek(f, (long)(slot * 4096u), SEEK_SET) != 0 || abi->fread(sdw_dst, 1, 4096, f) != 4096)
            a->rfail++;
        for (unsigned i = 0; i < 1024; i++)
            if (sdw_dst[i] != (base | i)) {
                if (!n++ && !pass) { at = i; was = sdw_dst[i]; }
            }
        if (!pass) {
            a->reads++;
            if (!n) return;
            bad = n;
            a->bad++;
            abi->HAL_Delay(20);
            /* another place first, so the second look is a fresh card read */
            abi->fseek(f, (long)(((slot + 200u) % SDW_SLOTS) * 4096u), SEEK_SET);
            abi->fread(sdw_dst, 1, 4096, f);
        } else {
            if (n) a->bad_again++;
            if (sdw_logged < SDW_LOG) {
                volatile uint32_t *l = sdw_log[sdw_logged++];
                l[0] = arm; l[1] = slot; l[2] = sdw_gen[slot]; l[3] = when;
                l[4] = at; l[5] = bad; l[6] = was; l[7] = n ? sdw_dst[at] : base | at;
            }
        }
    }
}

static void sdw_write(FILE *f, unsigned arm, uint32_t slot)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    volatile sdw_arm_t *a = &sdw_arm[arm];
    uint32_t g = ++sdw_gen[slot], us;
    for (unsigned i = 0; i < 1024; i++) sdw_src[i] = slot << 22 | (g & 0xFFFu) << 10 | i;
    uint32_t t = DWT_CYCCNT;
    size_t ok = 0;
    if (abi->fseek(f, (long)(slot * 4096u), SEEK_SET) == 0)
        ok = arm ? sd_fwrite(sdw_src, 4096, f) : abi->fwrite(sdw_src, 1, 4096, f);
    us = pgf_us(DWT_CYCCNT - t);
    if (ok != 4096) a->wfail++;
    a->writes++; a->us += us;
    if (us > a->us_worst) a->us_worst = us;
}

static void sdw_stress(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    static uint8_t ran;
    if (ran) return;
    ran = 1;
    char path[sizeof(pgf_path)];
    strcpy(path, pgf_path);
    strcpy(strrchr(path, '/') + 1, "x86test.swp");
    FILE *f = abi->fopen(path, "wb");
    if (!f) { sdw_flags |= 4; return; }
    abi->fclose(f);
    f = abi->fopen(path, "r+b");
    if (!f) { sdw_flags |= 8; return; }
    for (uint32_t s = 0; s < SDW_SLOTS; s++) {          /* every slot holds something known */
        sdw_write(f, 0, s);
        abi->wdog_refresh();
    }
    sdw_gen[5]++;                                        /* control: a page that was NOT written must be seen */
    sdw_check(f, 0, 5, 3);
    sdw_control = sdw_arm[0].bad;                        /* 1, or the test is blind */
    sdw_logged = 0;
    sdw_write(f, 0, 5);
    for (unsigned i = 0; i < SDW_ARMS * sizeof(sdw_arm_t) / 4; i++) ((volatile uint32_t *)sdw_arm)[i] = 0;
    for (sdw_round = 0; sdw_round < X86_SDW_STRESS; sdw_round++)
        for (unsigned arm = 0; arm < SDW_ARMS; arm++) {
            uint16_t done[SDW_BATCH];
            for (unsigned i = 0; i < SDW_BATCH; i++) {
                done[i] = (uint16_t)(sdw_rnd() % SDW_SLOTS);
                sdw_write(f, arm, done[i]);
                if (sdw_rnd() & 1) sdw_check(f, arm, sdw_rnd() % SDW_SLOTS, 1);
                abi->wdog_refresh();
            }
            for (unsigned i = 0; i < SDW_BATCH; i++) {
                sdw_check(f, arm, done[i], 2);
                abi->wdog_refresh();
            }
        }
    abi->fclose(f);
    sdw_done = 1;
}
