/* gmrunner, PC prototype: run a data.win headless and write frames as PNG.
 *
 *   gmrunner DATA.WIN [--frames N] [--every K] [--out DIR]
 *                     [--press FRAME:KEY[:LEN]]... [--room NAME] [-v]
 *
 * KEY is left/right/up/down/enter/esc/space, a letter, or a decimal vk code.
 * A press holds the key for LEN frames (default 6).
 */
#include "gm.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct { long frame; int key, len; } Press;

static int parse_key(const char *s)
{
    static const struct { const char *n; int k; } names[] = {
        {"left", 37}, {"up", 38}, {"right", 39}, {"down", 40}, {"enter", 13},
        {"esc", 27}, {"space", 32}, {"shift", 16}, {"ctrl", 17},
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!strcmp(s, names[i].n)) return names[i].k;
    if (strlen(s) == 1 && isalpha((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    return atoi(s);
}

int main(int argc, char **argv)
{
    const char *path = NULL, *out = "gmrunner-out", *start_room = NULL;
    long frames = 600, every = 60;
    int verbose = 0;
    Press press[256];
    int npress = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atol(argv[++i]);
        else if (!strcmp(argv[i], "--every") && i + 1 < argc) every = atol(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--room") && i + 1 < argc) start_room = argv[++i];
        else if (!strcmp(argv[i], "--press") && i + 1 < argc && npress < 256) {
            char buf[64];
            snprintf(buf, sizeof buf, "%s", argv[++i]);
            char *a = strtok(buf, ":"), *b = strtok(NULL, ":"), *c = strtok(NULL, ":");
            if (!a || !b) { fprintf(stderr, "--press FRAME:KEY[:LEN]\n"); return 2; }
            press[npress].frame = atol(a);
            press[npress].key = parse_key(b);
            press[npress].len = c ? atoi(c) : 6;
            npress++;
        } else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (argv[i][0] != '-' && !path) path = argv[i];
        else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
    }
    if (!path) {
        fprintf(stderr, "usage: gmrunner DATA.WIN [--frames N] [--every K] [--out DIR]"
                        " [--press FRAME:KEY[:LEN]] [--room NAME] [-v]\n");
        return 2;
    }
    Game g;
    if (game_load(&g, path)) return 1;
    printf("%s: %dx%d, %d rooms, %d objects, %d code entries\n", g.name, g.win_w,
           g.win_h, g.nrooms, g.nobjects, g.ncodes);
    mkdir(out, 0755);
    if (runtime_init(&g)) return 1;
    R->verbose = verbose;
    if (start_room) {
        int r = game_find_room(&g, start_room);
        if (r < 0) { fprintf(stderr, "no room %s\n", start_room); return 1; }
        room_goto(r);
    }
    for (long f = 0; f < frames && !R->quit; f++) {
        memset(R->key, 0, sizeof R->key);
        for (int k = 0; k < npress; k++)
            if (f >= press[k].frame && f < press[k].frame + press[k].len) {
                R->key[press[k].key] = 1;
                R->keyboard_lastkey = press[k].key;
            }
        int room_before = R->room;
        runtime_frame();
        if (verbose && R->room != room_before)
            printf("frame %ld: room %s\n", f, g.rooms[R->room].name);
        if (every > 0 && (f + 1) % every == 0) {
            char p[512];
            snprintf(p, sizeof p, "%s/frame%05ld.png", out, f + 1);
            fb_write_png(p);
        }
    }
    printf("ran %llu frames, ended in room %s with %d instances\n",
           (unsigned long long)R->frame, g.rooms[R->room].name, R->ninst);
    return 0;
}
