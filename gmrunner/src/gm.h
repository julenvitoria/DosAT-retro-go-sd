/* gmrunner -- a GameMaker Studio 1.x (bytecode 14) runner, PC prototype.
 *
 * Plays a game from its own data.win. Nothing of the game is in this tree:
 * the user brings the file. The reference for every layout read here is
 * gmrunner/tools/gmwin.py, which was checked against a real file first.
 *
 * Written for a later port to the Game & Watch (STM32H7B0, Cortex-M7, ~1 MB
 * of RAM): plain C99, no threads, no OS beyond stdio. The PC build keeps the
 * whole file in memory; the port will not, which is why every table below is
 * an index into the file rather than a copy of it.
 */
#ifndef GM_H
#define GM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---------------------------------------------------------------- values */

enum { V_REAL = 0, V_STR, V_ARR, V_UNDEF };

typedef struct GmStr {
    int rc;
    int len;
    char s[];
} GmStr;

struct GmArr;

typedef struct Value {
    uint8_t t;
    union {
        double r;
        GmStr *s;
        struct GmArr *a;
    };
} Value;

/* GMS1 arrays: up to two dimensions, rows grown on write. Copy semantics
   are by reference here (the game never relies on copy-on-write). */
typedef struct GmArr {
    int rc;
    int nrows;
    struct { int n; Value *v; } *rows;
} GmArr;

Value v_real(double r);
Value v_undef(void);
Value v_str(const char *s);
Value v_strn(const char *s, int n);
void v_inc(Value v);
void v_dec(Value v);
double v_num(Value v);
const char *v_cstr(Value v);         /* "" for non-strings */
bool v_truthy(Value v);
Value v_tostring(Value v);           /* new reference */

/* ------------------------------------------------------------ data.win */

typedef struct Tpag {
    uint16_t sx, sy, sw, sh, tx, ty, tw, th, bw, bh, page;
} Tpag;

typedef struct Sprite {
    const char *name;
    int w, h;
    int bl, br, bb, bt;              /* bbox left, right, bottom, top */
    int ox, oy;
    int nframes;
    const Tpag **frames;
    int nmasks;
    const uint8_t **masks;           /* 1 bit per pixel, rows padded */
} Sprite;

typedef struct Background {
    const char *name;
    const Tpag *tpag;
} Background;

/* events: Create 0, Destroy 1, Alarm 2, Step 3, Collision 4, Keyboard 5,
   Mouse 6, Other 7, Draw 8, KeyPress 9, KeyRelease 10, Trigger 11 */
enum { EV_CREATE, EV_DESTROY, EV_ALARM, EV_STEP, EV_COLLISION, EV_KEYBOARD,
       EV_MOUSE, EV_OTHER, EV_DRAW, EV_KEYPRESS, EV_KEYRELEASE, EV_TRIGGER,
       EV_NTYPES };

typedef struct Event {
    int sub;
    int code;                        /* index into codes, -1 none */
} Event;

typedef struct Object {
    const char *name;
    int sprite, visible, solid, depth, persistent, parent, mask;
    int nev[EV_NTYPES];
    Event *ev[EV_NTYPES];
} Object;

typedef struct RoomBg {
    int enabled, foreground, bg, x, y, htiled, vtiled, hspeed, vspeed, stretch;
} RoomBg;

typedef struct RoomView {
    int enabled, xview, yview, wview, hview, xport, yport, wport, hport;
    int hborder, vborder, hspeed, vspeed, object;
} RoomView;

typedef struct RoomInst {
    int x, y, obj, id, code;
    float sx, sy;
    uint32_t color;
    float rot;
} RoomInst;

typedef struct RoomTile {
    int x, y, bg, sx, sy, w, h, depth, id;
    float scx, scy;
    uint32_t color;
} RoomTile;

typedef struct Room {
    const char *name, *caption;
    int w, h, speed, persistent;
    uint32_t bgcolor;
    int draw_bgcolor, code, flags;
    RoomBg bgs[8];
    RoomView views[8];
    int ninst, ntiles;
    RoomInst *inst;
    RoomTile *tiles;
} Room;

typedef struct PathPt { float x, y, speed; } PathPt;
typedef struct Path {
    const char *name;
    int smooth, closed, precision, n;
    PathPt *pt;
    double length;
} Path;

typedef struct Code {
    const char *name;
    const uint32_t *ins;             /* little-endian words, in the file */
    int nwords;
} Code;

typedef struct Sound {
    const char *name;
    int audio;                       /* AUDO index, -1 none */
    double seconds;                  /* length, for audio_is_playing */
} Sound;

typedef struct Game {
    uint8_t *d;
    size_t size;
    const char *name;
    int win_w, win_h;
    int nstrings; const char **strings;
    int ntpag; Tpag *tpags;
    int ntex; const uint8_t **tex_png; uint32_t *tex_png_len;
    int nsprites; Sprite *sprites;
    int nbgs; Background *bgs;
    int nobjects; Object *objects;
    int nrooms; Room *rooms;
    int npaths; Path *paths;
    int ncodes; Code *codes;
    int nscripts; const char **script_names; int *script_code;
    int nsounds; Sound *sounds;
    int naudio; const uint8_t **audio; uint32_t *audio_len;
    int nvars; const char **var_names;
    int nfuncs; const char **func_names;
    /* the patched reference of each Push/Pop/Call: instruction word index
       within the file -> VARI/FUNC index (kept as a sorted map) */
    int nrefs; uint32_t *ref_at; int32_t *ref_idx;
} Game;

int  game_load(Game *g, const char *path);   /* 0 ok, prints the reason */
int  game_ref(const Game *g, const uint32_t *ins); /* -1 if none */
int  game_find_room(const Game *g, const char *name);

/* ------------------------------------------------------------ instances */

#define NALARM 12

typedef struct Inst {
    int id, obj;
    bool active, dead, created;
    double x, y, xprev, yprev, xstart, ystart;
    double hspeed, vspeed, friction, gravity, gravity_dir;
    double speed, dir;               /* kept with hspeed/vspeed: GML keeps a
                                        direction even while speed is 0 */
    int sprite, mask;
    double image_index, image_speed, xscale, yscale, angle, alpha;
    int blend;
    int depth;
    bool visible, solid, persistent;
    double alarm[NALARM];
    int path;
    double path_pos, path_speed, path_scale, path_orient;
    int path_end;
    double path_x0, path_y0;
    Value *vars;                     /* one slot per VARI entry */
} Inst;

/* ------------------------------------------------------------ runtime */

#define VIEWS 8
#define BGS 8

typedef struct Font {
    int sprite, first;
    bool prop;
    int sep;
} Font;

typedef struct Runtime {
    Game *g;
    int ninst, cap;
    Inst **inst;                     /* creation order */
    int next_id;
    int room, pending_room;
    bool restart, quit;
    int room_w, room_h;
    char room_caption[128];
    RoomView view[VIEWS];
    bool views_enabled;
    RoomBg bg[BGS];
    double bg_alpha[BGS];
    Room *cur;
    int ntiles; RoomTile *tiles;     /* live copy: tile_layer_* edit it */
    Value *globals;
    double score, lives, health;
    uint64_t frame;
    /* input: keyboard state indexed by vk code */
    uint8_t key[256], key_prev[256];
    int keyboard_lastkey;
    /* drawing state */
    uint32_t draw_color;
    double draw_alpha;
    int halign, valign, font;
    int nfonts; Font fonts[16];
    /* sound */
    int nplaying; struct { int handle, sound; double until; } playing[64];
    int next_handle;
    /* ini */
    char ini_path[256];
    /* framebuffer of the first view's size, RGBA */
    int fb_w, fb_h;
    uint32_t *fb;
    uint32_t **pages; int *page_w, *page_h;
    uint64_t rng;
    int verbose;
} Runtime;

extern Runtime *R;

Inst *inst_create(int obj, double x, double y, bool run_create);
Inst *inst_by_id(int id);
void  inst_destroy(Inst *i, bool run_event);
void  event_perform(Inst *self, Inst *other, int type, int sub);
void  event_inherited(Inst *self, Inst *other);
bool  object_is(int obj, int ancestor);  /* obj == ancestor or descends */
const Sprite *inst_mask_sprite(const Inst *i);
void  inst_bbox(const Inst *i, double x, double y,
                double *l, double *t, double *r, double *b);
bool  inst_collide(const Inst *a, double ax, double ay, const Inst *b);
bool  inst_point(const Inst *i, double px, double py);
void  inst_sync_polar(Inst *i);         /* speed/dir from hspeed/vspeed */
void  room_goto(int room);
void  runtime_frame(void);
int   runtime_init(Game *g);

/* targets of `with`, `instance_number` and friends: an instance id, an
   object index (with descendants), or all (-3) */
int   target_list(int target, Inst *self, Inst *other, Inst ***out);

/* VM */
Value vm_run(int code, Inst *self, Inst *other, int argc, Value *argv);
Value builtin_get(Inst *self, int var, int index, bool *handled);
bool  builtin_set(Inst *self, int var, int index, Value v);
int   builtin_var_id(const char *name);      /* -1 if not a builtin var */
typedef Value (*BuiltinFn)(Inst *self, Inst *other, int argc, Value *argv);
BuiltinFn builtin_fn(const char *name);
void  unimplemented(const char *what);

/* drawing */
void  draw_init(void);
void  draw_clear(uint32_t rgb);
void  draw_sprite(int spr, int frame, double x, double y, double xs, double ys,
                  double angle, uint32_t blend, double alpha);
void  draw_part(const Tpag *t, int sx, int sy, int sw, int sh, double x,
                double y, double xs, double ys, uint32_t blend, double alpha);
void  draw_background(int bg, double x, double y, bool htile, bool vtile,
                      double alpha);
void  draw_text(double x, double y, const char *s);
void  draw_rect(double x1, double y1, double x2, double y2, uint32_t c,
                double alpha);
int   fb_write_png(const char *path);
extern double draw_ox, draw_oy;      /* room -> framebuffer offset */

double gm_random(double n);

#endif
