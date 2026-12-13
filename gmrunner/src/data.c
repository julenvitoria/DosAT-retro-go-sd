/* data.win loader (bytecode 14). Layouts: gmrunner/tools/gmwin.py. */
#include "gm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Game *G;

static uint32_t u32(size_t o) { uint32_t v; memcpy(&v, G->d + o, 4); return v; }
static int32_t  i32(size_t o) { int32_t v; memcpy(&v, G->d + o, 4); return v; }
static float    f32(size_t o) { float v; memcpy(&v, G->d + o, 4); return v; }
static const char *cstr(uint32_t p) { return p ? (const char *)G->d + p : ""; }

typedef struct { size_t off, size; } Chunk;
static Chunk chunk[32];
static char chunk_tag[32][5];
static int nchunk;

static Chunk find(const char *tag)
{
    for (int i = 0; i < nchunk; i++)
        if (!memcmp(chunk_tag[i], tag, 4))
            return chunk[i];
    Chunk none = {0, 0};
    return none;
}

/* u32 count, then count absolute pointers */
static int plist(size_t at, uint32_t **out)
{
    int n = (int)u32(at);
    *out = (uint32_t *)(G->d + at + 4);
    return n;
}

static int chunk_list(const char *tag, uint32_t **out)
{
    Chunk c = find(tag);
    if (!c.size) { *out = NULL; return 0; }
    return plist(c.off, out);
}

static uint32_t *tpag_ptrs; static int ntpag_ptrs;
static const Tpag *tpag_at(uint32_t p)
{
    /* the TPAG list is in file order, so a binary search finds an entry */
    int lo = 0, hi = ntpag_ptrs - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        uint32_t v; memcpy(&v, &tpag_ptrs[m], 4);
        if (v == p) return &G->tpags[m];
        if (v < p) lo = m + 1; else hi = m - 1;
    }
    return NULL;
}

static double wav_seconds(const uint8_t *a, uint32_t n)
{
    uint32_t rate = 44100, ch = 1, bits = 16, data = 0, o = 12;
    while (o + 8 <= n) {
        uint32_t cs; memcpy(&cs, a + o + 4, 4);
        if (!memcmp(a + o, "fmt ", 4)) {
            uint16_t c16, b16; memcpy(&c16, a + o + 10, 2);
            memcpy(&rate, a + o + 12, 4); memcpy(&b16, a + o + 22, 2);
            ch = c16; bits = b16;
        } else if (!memcmp(a + o, "data", 4)) {
            data = cs;
        }
        o += 8 + cs + (cs & 1);
    }
    return rate ? (double)data / (rate * ch * (bits / 8)) : 0;
}

static double ogg_seconds(const uint8_t *a, uint32_t n)
{
    /* sample rate from the identification header, length from the granule
       position of the last page */
    uint32_t rate = 0;
    for (uint32_t i = 0; i + 16 < n && i < 256; i++)
        if (a[i] == 1 && !memcmp(a + i + 1, "vorbis", 6)) {
            memcpy(&rate, a + i + 12, 4);
            break;
        }
    uint64_t gran = 0;
    for (uint32_t i = n >= 27 ? n - 27 : 0; i > 0; i--)
        if (!memcmp(a + i, "OggS", 4)) { memcpy(&gran, a + i + 6, 8); break; }
    return rate ? (double)gran / rate : 0;
}

int game_ref(const Game *g, const uint32_t *ins)
{
    uint32_t w = (uint32_t)((const uint8_t *)ins - g->d);
    int lo = 0, hi = g->nrefs - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (g->ref_at[m] == w) return g->ref_idx[m];
        if (g->ref_at[m] < w) lo = m + 1; else hi = m - 1;
    }
    return -1;
}

int game_find_room(const Game *g, const char *name)
{
    for (int i = 0; i < g->nrooms; i++)
        if (!strcmp(g->rooms[i].name, name)) return i;
    return -1;
}

typedef struct { uint32_t at; int32_t idx; } Ref;
static int ref_cmp(const void *a, const void *b)
{
    uint32_t x = ((const Ref *)a)->at, y = ((const Ref *)b)->at;
    return x < y ? -1 : x > y;
}

/* VARI/FUNC: 12-byte entries (name, occurrences, first address); each
   referencing instruction's operand holds the distance to the next one in
   its low 24 bits. FUNC references are stored with bit 30 set. */
static int load_refs(const char *tag, const char ***names, Ref *refs, int nref,
                     uint32_t flag)
{
    Chunk c = find(tag);
    int n = (int)(c.size / 12);
    *names = calloc(n, sizeof(char *));
    for (int k = 0; k < n; k++) {
        size_t e = c.off + 12 * k;
        (*names)[k] = cstr(u32(e));
        uint32_t occ = u32(e + 4), addr = u32(e + 8);
        for (uint32_t j = 0; j < occ; j++) {
            refs[nref].at = addr;
            refs[nref].idx = (int32_t)(k | flag);
            nref++;
            addr += u32(addr + 4) & 0x00FFFFFF;
        }
    }
    return nref;
}

int game_load(Game *g, const char *path)
{
    memset(g, 0, sizeof *g);
    G = g;
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    fseek(f, 0, SEEK_END);
    g->size = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    g->d = malloc(g->size);
    if (fread(g->d, 1, g->size, f) != g->size) { fclose(f); return -1; }
    fclose(f);
    if (memcmp(g->d, "FORM", 4)) { fprintf(stderr, "not a data.win\n"); return -1; }
    for (size_t o = 8; o + 8 <= g->size && nchunk < 32; ) {
        memcpy(chunk_tag[nchunk], g->d + o, 4);
        chunk[nchunk].off = o + 8;
        chunk[nchunk].size = u32(o + 4);
        o += 8 + chunk[nchunk].size;
        nchunk++;
    }
    size_t gen = find("GEN8").off;
    if (g->d[gen + 1] != 14) {
        fprintf(stderr, "bytecode version %d, this runner reads 14\n", g->d[gen + 1]);
        return -1;
    }
    g->name = cstr(u32(gen + 0x28));
    g->win_w = (int)u32(gen + 0x3C);
    g->win_h = (int)u32(gen + 0x40);

    uint32_t *p;
    g->nstrings = chunk_list("STRG", &p);
    g->strings = calloc(g->nstrings, sizeof(char *));
    for (int i = 0; i < g->nstrings; i++) {
        uint32_t v; memcpy(&v, &p[i], 4);
        g->strings[i] = cstr(v + 4);   /* STRG points at the length */
    }

    ntpag_ptrs = g->ntpag = chunk_list("TPAG", &tpag_ptrs);
    g->tpags = calloc(g->ntpag, sizeof(Tpag));
    for (int i = 0; i < g->ntpag; i++) {
        uint32_t v; memcpy(&v, &tpag_ptrs[i], 4);
        memcpy(&g->tpags[i], g->d + v, sizeof(Tpag));
    }

    g->ntex = chunk_list("TXTR", &p);
    g->tex_png = calloc(g->ntex, sizeof(void *));
    g->tex_png_len = calloc(g->ntex, sizeof(uint32_t));
    for (int i = 0; i < g->ntex; i++) {
        uint32_t v; memcpy(&v, &p[i], 4);
        uint32_t png = u32(v + 4);
        g->tex_png[i] = g->d + png;
        /* the PNG runs to the next entry's, or the chunk end */
        uint32_t end = (uint32_t)(find("TXTR").off + find("TXTR").size);
        if (i + 1 < g->ntex) { uint32_t nx; memcpy(&nx, &p[i + 1], 4); end = u32(nx + 4); }
        g->tex_png_len[i] = end - png;
    }

    g->nsprites = chunk_list("SPRT", &p);
    g->sprites = calloc(g->nsprites, sizeof(Sprite));
    for (int i = 0; i < g->nsprites; i++) {
        uint32_t s; memcpy(&s, &p[i], 4);
        Sprite *sp = &g->sprites[i];
        sp->name = cstr(u32(s));
        sp->w = (int)u32(s + 4); sp->h = (int)u32(s + 8);
        sp->bl = i32(s + 12); sp->br = i32(s + 16);
        sp->bb = i32(s + 20); sp->bt = i32(s + 24);
        sp->ox = i32(s + 48); sp->oy = i32(s + 52);
        size_t o = s + 56;
        sp->nframes = (int)u32(o);
        sp->frames = calloc(sp->nframes ? sp->nframes : 1, sizeof(Tpag *));
        for (int k = 0; k < sp->nframes; k++)
            sp->frames[k] = tpag_at(u32(o + 4 + 4 * k));
        o += 4 + 4 * sp->nframes;
        sp->nmasks = (int)u32(o);
        o += 4;
        sp->masks = calloc(sp->nmasks ? sp->nmasks : 1, sizeof(uint8_t *));
        size_t stride = (size_t)((sp->w + 7) / 8);
        for (int k = 0; k < sp->nmasks; k++) {
            sp->masks[k] = g->d + o;
            o += stride * sp->h;
        }
    }

    g->nbgs = chunk_list("BGND", &p);
    g->bgs = calloc(g->nbgs, sizeof(Background));
    for (int i = 0; i < g->nbgs; i++) {
        uint32_t b; memcpy(&b, &p[i], 4);
        g->bgs[i].name = cstr(u32(b));
        g->bgs[i].tpag = tpag_at(u32(b + 16));
    }

    g->nobjects = chunk_list("OBJT", &p);
    g->objects = calloc(g->nobjects, sizeof(Object));
    for (int i = 0; i < g->nobjects; i++) {
        uint32_t ob; memcpy(&ob, &p[i], 4);
        Object *o = &g->objects[i];
        o->name = cstr(u32(ob));
        o->sprite = i32(ob + 4); o->visible = (int)u32(ob + 8);
        o->solid = (int)u32(ob + 12); o->depth = i32(ob + 16);
        o->persistent = (int)u32(ob + 20); o->parent = i32(ob + 24);
        o->mask = i32(ob + 28);
        int vcount = i32(ob + 32 + 32);
        size_t ev = ob + 32 + 48 + 8 * (vcount > 0 ? vcount : 0);
        uint32_t *types;
        int nt = plist(ev, &types);
        for (int t = 0; t < nt && t < EV_NTYPES; t++) {
            uint32_t tp; memcpy(&tp, &types[t], 4);
            uint32_t *subs;
            int ns = plist(tp, &subs);
            o->nev[t] = ns;
            o->ev[t] = calloc(ns ? ns : 1, sizeof(Event));
            for (int s = 0; s < ns; s++) {
                uint32_t sp; memcpy(&sp, &subs[s], 4);
                o->ev[t][s].sub = (int)u32(sp);
                o->ev[t][s].code = -1;
                uint32_t *acts;
                int na = plist(sp + 4, &acts);
                if (na > 0) {
                    uint32_t ap; memcpy(&ap, &acts[0], 4);
                    o->ev[t][s].code = i32(ap + 32);
                }
            }
        }
    }

    g->nrooms = chunk_list("ROOM", &p);
    g->rooms = calloc(g->nrooms, sizeof(Room));
    for (int i = 0; i < g->nrooms; i++) {
        uint32_t r; memcpy(&r, &p[i], 4);
        Room *rm = &g->rooms[i];
        rm->name = cstr(u32(r)); rm->caption = cstr(u32(r + 4));
        rm->w = (int)u32(r + 8); rm->h = (int)u32(r + 12);
        rm->speed = (int)u32(r + 16); rm->persistent = (int)u32(r + 20);
        rm->bgcolor = u32(r + 24); rm->draw_bgcolor = (int)u32(r + 28);
        rm->code = i32(r + 32); rm->flags = (int)u32(r + 36);
        uint32_t *l;
        int n = plist(u32(r + 40), &l);
        for (int k = 0; k < n && k < 8; k++) {
            uint32_t b; memcpy(&b, &l[k], 4);
            int32_t *q = (int32_t *)(g->d + b);
            RoomBg *bg = &rm->bgs[k];
            memcpy(bg, q, sizeof(RoomBg));
        }
        n = plist(u32(r + 44), &l);
        for (int k = 0; k < n && k < 8; k++) {
            uint32_t v; memcpy(&v, &l[k], 4);
            memcpy(&rm->views[k], g->d + v, sizeof(RoomView));
        }
        n = plist(u32(r + 48), &l);
        rm->ninst = n;
        rm->inst = calloc(n ? n : 1, sizeof(RoomInst));
        for (int k = 0; k < n; k++) {
            uint32_t q; memcpy(&q, &l[k], 4);
            RoomInst *ri = &rm->inst[k];
            ri->x = i32(q); ri->y = i32(q + 4); ri->obj = i32(q + 8);
            ri->id = (int)u32(q + 12); ri->code = i32(q + 16);
            ri->sx = f32(q + 20); ri->sy = f32(q + 24);
            ri->color = u32(q + 28); ri->rot = f32(q + 32);
        }
        n = plist(u32(r + 52), &l);
        rm->ntiles = n;
        rm->tiles = calloc(n ? n : 1, sizeof(RoomTile));
        for (int k = 0; k < n; k++) {
            uint32_t t; memcpy(&t, &l[k], 4);
            RoomTile *rt = &rm->tiles[k];
            rt->x = i32(t); rt->y = i32(t + 4); rt->bg = i32(t + 8);
            rt->sx = i32(t + 12); rt->sy = i32(t + 16); rt->w = i32(t + 20);
            rt->h = i32(t + 24); rt->depth = i32(t + 28); rt->id = i32(t + 32);
            rt->scx = f32(t + 36); rt->scy = f32(t + 40); rt->color = u32(t + 44);
        }
    }

    g->npaths = chunk_list("PATH", &p);
    g->paths = calloc(g->npaths ? g->npaths : 1, sizeof(Path));
    for (int i = 0; i < g->npaths; i++) {
        uint32_t q; memcpy(&q, &p[i], 4);
        Path *pa = &g->paths[i];
        pa->name = cstr(u32(q));
        pa->smooth = (int)u32(q + 4); pa->closed = (int)u32(q + 8);
        pa->precision = (int)u32(q + 12);
        pa->n = (int)u32(q + 16);
        pa->pt = (PathPt *)(g->d + q + 20);
        double len = 0;
        for (int k = 1; k < pa->n + (pa->closed ? 1 : 0); k++) {
            PathPt a, b;
            memcpy(&a, &pa->pt[(k - 1) % pa->n], sizeof a);
            memcpy(&b, &pa->pt[k % pa->n], sizeof b);
            double dx = b.x - a.x, dy = b.y - a.y;
            len += __builtin_sqrt(dx * dx + dy * dy);
        }
        pa->length = len;
    }

    g->ncodes = chunk_list("CODE", &p);
    g->codes = calloc(g->ncodes, sizeof(Code));
    for (int i = 0; i < g->ncodes; i++) {
        uint32_t c; memcpy(&c, &p[i], 4);
        g->codes[i].name = cstr(u32(c));
        g->codes[i].nwords = (int)(u32(c + 4) / 4);
        g->codes[i].ins = (const uint32_t *)(g->d + c + 8);
    }

    g->nscripts = chunk_list("SCPT", &p);
    g->script_names = calloc(g->nscripts ? g->nscripts : 1, sizeof(char *));
    g->script_code = calloc(g->nscripts ? g->nscripts : 1, sizeof(int));
    for (int i = 0; i < g->nscripts; i++) {
        uint32_t s; memcpy(&s, &p[i], 4);
        g->script_names[i] = cstr(u32(s));
        g->script_code[i] = i32(s + 4);
    }

    g->naudio = chunk_list("AUDO", &p);
    g->audio = calloc(g->naudio ? g->naudio : 1, sizeof(void *));
    g->audio_len = calloc(g->naudio ? g->naudio : 1, sizeof(uint32_t));
    for (int i = 0; i < g->naudio; i++) {
        uint32_t a; memcpy(&a, &p[i], 4);
        g->audio_len[i] = u32(a);
        g->audio[i] = g->d + a + 4;
    }
    g->nsounds = chunk_list("SOND", &p);
    g->sounds = calloc(g->nsounds ? g->nsounds : 1, sizeof(Sound));
    for (int i = 0; i < g->nsounds; i++) {
        uint32_t s; memcpy(&s, &p[i], 4);
        Sound *so = &g->sounds[i];
        so->name = cstr(u32(s));
        so->audio = i32(s + 32);
        if (so->audio >= 0 && so->audio < g->naudio) {
            const uint8_t *a = g->audio[so->audio];
            uint32_t n = g->audio_len[so->audio];
            so->seconds = !memcmp(a, "RIFF", 4) ? wav_seconds(a, n)
                        : !memcmp(a, "OggS", 4) ? ogg_seconds(a, n) : 0;
        }
    }

    /* references: count first, then fill and sort by address */
    Chunk cv = find("VARI"), cf = find("FUNC");
    int total = 0;
    for (size_t e = cv.off; e < cv.off + cv.size; e += 12) total += (int)u32(e + 4);
    for (size_t e = cf.off; e < cf.off + cf.size; e += 12) total += (int)u32(e + 4);
    Ref *refs = calloc(total ? total : 1, sizeof(Ref));
    int nr = load_refs("VARI", &g->var_names, refs, 0, 0);
    g->nvars = (int)(cv.size / 12);
    nr = load_refs("FUNC", &g->func_names, refs, nr, 0x40000000u);
    g->nfuncs = (int)(cf.size / 12);
    qsort(refs, nr, sizeof(Ref), ref_cmp);
    g->nrefs = nr;
    g->ref_at = calloc(nr ? nr : 1, sizeof(uint32_t));
    g->ref_idx = calloc(nr ? nr : 1, sizeof(int32_t));
    for (int i = 0; i < nr; i++) { g->ref_at[i] = refs[i].at; g->ref_idx[i] = refs[i].idx; }
    free(refs);
    return 0;
}
