/* Instances, events, motion, collisions, rooms and the frame loop.
 *
 * Frame order follows GameMaker Studio 1.x: Begin Step, alarms, Step, motion
 * (friction, gravity, speed, paths), outside/boundary events, collisions, End
 * Step, animation, Draw, Draw GUI, then a pending room change.
 */
#include "gm.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Runtime *R;

/* --------------------------------------------------------------- objects */

bool object_is(int obj, int ancestor)
{
    Game *g = R->g;
    for (int depth = 0; obj >= 0 && obj < g->nobjects && depth < 64; depth++) {
        if (obj == ancestor) return true;
        obj = g->objects[obj].parent;
    }
    return false;
}

/* the code of an event, inherited from the nearest ancestor that has it */
static int find_event(int obj, int type, int sub, int *owner)
{
    Game *g = R->g;
    for (int depth = 0; obj >= 0 && obj < g->nobjects && depth < 64; depth++) {
        Object *o = &g->objects[obj];
        for (int k = 0; k < o->nev[type]; k++)
            if (o->ev[type][k].sub == sub) {
                if (owner) *owner = obj;
                return o->ev[type][k].code;
            }
        obj = o->parent;
    }
    return -1;
}

/* the event being run, for event_inherited() */
static struct { int obj, type, sub; } evstack[64];
static int nevstack;

static void run_event_code(Inst *self, Inst *other, int owner, int type, int sub, int code)
{
    if (code < 0 || nevstack >= 64) return;
    evstack[nevstack].obj = owner;
    evstack[nevstack].type = type;
    evstack[nevstack].sub = sub;
    nevstack++;
    Value r = vm_run(code, self, other, 0, NULL);
    v_dec(r);
    nevstack--;
}

void event_perform(Inst *self, Inst *other, int type, int sub)
{
    if (!self || self->dead) return;
    int owner = -1;
    int code = find_event(self->obj, type, sub, &owner);
    run_event_code(self, other, owner, type, sub, code);
}

/* event_inherited(): the same event, starting from the running owner's parent */
void event_inherited(Inst *self, Inst *other)
{
    if (!nevstack) return;
    int obj = evstack[nevstack - 1].obj;
    int type = evstack[nevstack - 1].type, sub = evstack[nevstack - 1].sub;
    if (obj < 0) return;
    int parent = R->g->objects[obj].parent;
    int owner = -1;
    int code = find_event(parent, type, sub, &owner);
    run_event_code(self, other, owner, type, sub, code);
}

static bool has_event(int obj, int type, int sub)
{
    return find_event(obj, type, sub, NULL) >= 0;
}

/* -------------------------------------------------------------- instances */

Inst *inst_by_id(int id)
{
    for (int k = 0; k < R->ninst; k++)
        if (R->inst[k]->id == id && !R->inst[k]->dead) return R->inst[k];
    return NULL;
}

static Inst *inst_new(int obj, double x, double y, int id)
{
    Game *g = R->g;
    Inst *i = calloc(1, sizeof(Inst));
    i->vars = calloc(g->nvars, sizeof(Value));
    i->id = id > 0 ? id : R->next_id++;
    if (i->id >= R->next_id) R->next_id = i->id + 1;
    i->obj = obj;
    i->active = true;
    i->x = i->xprev = i->xstart = x;
    i->y = i->yprev = i->ystart = y;
    i->gravity_dir = 270;
    Object *o = &g->objects[obj];
    i->sprite = o->sprite;
    i->mask = o->mask;
    i->depth = o->depth;
    i->visible = o->visible;
    i->solid = o->solid;
    i->persistent = o->persistent;
    i->image_speed = 1;
    i->xscale = i->yscale = 1;
    i->alpha = 1;
    i->blend = 0xFFFFFF;
    i->path = -1;
    i->path_scale = 1;
    for (int k = 0; k < NALARM; k++) i->alarm[k] = -1;
    if (R->ninst == R->cap) {
        R->cap = R->cap ? R->cap * 2 : 256;
        R->inst = realloc(R->inst, R->cap * sizeof(Inst *));
    }
    R->inst[R->ninst++] = i;
    return i;
}

Inst *inst_create(int obj, double x, double y, bool run_create)
{
    if (obj < 0 || obj >= R->g->nobjects) return NULL;
    Inst *i = inst_new(obj, x, y, 0);
    if (run_create) event_perform(i, i, EV_CREATE, 0);
    i->created = true;
    return i;
}

static void inst_free(Inst *i)
{
    for (int k = 0; k < R->g->nvars; k++) v_dec(i->vars[k]);
    free(i->vars);
    free(i);
}

void inst_destroy(Inst *i, bool run_event)
{
    if (!i || i->dead) return;
    if (run_event) event_perform(i, i, EV_DESTROY, 0);
    i->dead = true;
}

static void compact(void)
{
    int n = 0;
    for (int k = 0; k < R->ninst; k++) {
        if (R->inst[k]->dead) inst_free(R->inst[k]);
        else R->inst[n++] = R->inst[k];
    }
    R->ninst = n;
}

int target_list(int target, Inst *self, Inst *other, Inst ***out)
{
    Inst **l = malloc((R->ninst + 1) * sizeof(Inst *));
    int n = 0;
    if (target == -1) { if (self) l[n++] = self; }
    else if (target == -2) { if (other) l[n++] = other; }
    else if (target >= 100000) {
        Inst *i = inst_by_id(target);
        if (i && i->active) l[n++] = i;
    } else if (target == -3 || target >= 0) {
        for (int k = 0; k < R->ninst; k++) {
            Inst *i = R->inst[k];
            if (i->dead || !i->active) continue;
            if (target == -3 || object_is(i->obj, target)) l[n++] = i;
        }
    }
    *out = l;
    return n;
}

/* ------------------------------------------------------------ collisions */

const Sprite *inst_mask_sprite(const Inst *i)
{
    Game *g = R->g;
    int s = i->mask >= 0 ? i->mask : i->sprite;
    return (s >= 0 && s < g->nsprites) ? &g->sprites[s] : NULL;
}

void inst_bbox(const Inst *i, double x, double y,
               double *l, double *t, double *r, double *b)
{
    const Sprite *s = inst_mask_sprite(i);
    if (!s) { *l = *r = x; *t = *b = y; return; }
    double x1 = x + (s->bl - s->ox) * i->xscale;
    double x2 = x + (s->br + 1 - s->ox) * i->xscale;
    double y1 = y + (s->bt - s->oy) * i->yscale;
    double y2 = y + (s->bb + 1 - s->oy) * i->yscale;
    *l = fmin(x1, x2); *r = fmax(x1, x2);
    *t = fmin(y1, y2); *b = fmax(y1, y2);
}

static bool mask_bit(const Inst *i, double x, double y, double wx, double wy)
{
    const Sprite *s = inst_mask_sprite(i);
    if (!s || !s->nmasks) return true;
    int m = 0;
    if (s->nmasks > 1) {
        int n = s->nmasks;
        m = ((int)floor(i->image_index) % n + n) % n;
    }
    double lx = (wx - x) / (i->xscale ? i->xscale : 1) + s->ox;
    double ly = (wy - y) / (i->yscale ? i->yscale : 1) + s->oy;
    int px = (int)floor(lx), py = (int)floor(ly);
    if (px < 0 || py < 0 || px >= s->w || py >= s->h) return false;
    int stride = (s->w + 7) / 8;
    return (s->masks[m][py * stride + px / 8] >> (7 - (px & 7))) & 1;
}

bool inst_collide(const Inst *a, double ax, double ay, const Inst *b)
{
    if (!inst_mask_sprite(a) || !inst_mask_sprite(b)) return false;
    double al, at, ar, ab, bl, bt, br, bb;
    inst_bbox(a, ax, ay, &al, &at, &ar, &ab);
    inst_bbox(b, b->x, b->y, &bl, &bt, &br, &bb);
    double l = fmax(al, bl), r = fmin(ar, br), t = fmax(at, bt), bo = fmin(ab, bb);
    if (l >= r || t >= bo) return false;
    for (int py = (int)floor(t); py < (int)ceil(bo); py++)
        for (int px = (int)floor(l); px < (int)ceil(r); px++) {
            double cx = px + 0.5, cy = py + 0.5;
            if (cx < l || cx >= r || cy < t || cy >= bo) continue;
            if (mask_bit(a, ax, ay, cx, cy) && mask_bit(b, b->x, b->y, cx, cy))
                return true;
        }
    return false;
}

bool inst_point(const Inst *i, double px, double py)
{
    double l, t, r, b;
    if (!inst_mask_sprite(i)) return false;
    inst_bbox(i, i->x, i->y, &l, &t, &r, &b);
    if (px < l || px >= r || py < t || py >= b) return false;
    return mask_bit(i, i->x, i->y, px, py);
}

/* ----------------------------------------------------------------- rooms */

static void load_room(int room, bool first)
{
    Game *g = R->g;
    Room *rm = &g->rooms[room];
    R->room = room;
    R->cur = rm;
    R->room_w = rm->w;
    R->room_h = rm->h;
    snprintf(R->room_caption, sizeof R->room_caption, "%s", rm->caption);
    R->views_enabled = (rm->flags & 1) != 0;
    memcpy(R->view, rm->views, sizeof R->view);
    memcpy(R->bg, rm->bgs, sizeof R->bg);
    for (int k = 0; k < BGS; k++) R->bg_alpha[k] = 1;
    free(R->tiles);
    R->ntiles = rm->ntiles;
    R->tiles = malloc((rm->ntiles ? rm->ntiles : 1) * sizeof(RoomTile));
    memcpy(R->tiles, rm->tiles, rm->ntiles * sizeof(RoomTile));

    /* placed instances: all created first, then each Create in list order,
       then the instance's own creation code */
    int start = R->ninst;
    for (int k = 0; k < rm->ninst; k++) {
        RoomInst *ri = &rm->inst[k];
        if (ri->obj < 0 || ri->obj >= g->nobjects) continue;
        /* a persistent instance already alive is not placed again */
        Inst *dup = inst_by_id(ri->id);
        if (dup) continue;
        Inst *i = inst_new(ri->obj, ri->x, ri->y, (int)ri->id);
        i->xscale = ri->sx;
        i->yscale = ri->sy;
        i->angle = ri->rot;
        i->blend = (int)(ri->color & 0xFFFFFF);
        i->alpha = ((ri->color >> 24) & 0xFF) / 255.0;
    }
    int end = R->ninst;
    for (int k = start; k < end; k++) {
        Inst *i = R->inst[k];
        event_perform(i, i, EV_CREATE, 0);
        RoomInst *ri = NULL;
        for (int q = 0; q < rm->ninst; q++)
            if ((int)rm->inst[q].id == i->id) { ri = &rm->inst[q]; break; }
        if (ri && ri->code >= 0 && !i->dead) {
            Value r = vm_run(ri->code, i, i, 0, NULL);
            v_dec(r);
        }
        i->created = true;
    }
    if (rm->code >= 0) {
        Value r = vm_run(rm->code, NULL, NULL, 0, NULL);
        v_dec(r);
    }
    int n = R->ninst;
    if (first)
        for (int k = 0; k < n; k++) event_perform(R->inst[k], R->inst[k], EV_OTHER, 2);
    n = R->ninst;
    for (int k = 0; k < n; k++) event_perform(R->inst[k], R->inst[k], EV_OTHER, 4);
    if (R->verbose)
        fprintf(stderr, "room %s (%dx%d): %d instances\n", rm->name, rm->w, rm->h, R->ninst);
}

void room_goto(int room)
{
    if (room >= 0 && room < R->g->nrooms) R->pending_room = room;
}

static void change_room(void)
{
    int n = R->ninst;
    for (int k = 0; k < n; k++) event_perform(R->inst[k], R->inst[k], EV_OTHER, 5);
    for (int k = 0; k < R->ninst; k++)
        if (!R->inst[k]->persistent) R->inst[k]->dead = true;
    compact();
    int room = R->pending_room;
    R->pending_room = -1;
    load_room(room, false);
}

/* ---------------------------------------------------------------- motion */

void inst_sync_polar(Inst *i)
{
    i->speed = hypot(i->hspeed, i->vspeed);
    if (i->speed > 0) {
        double d = atan2(-i->vspeed, i->hspeed) * 180 / M_PI;
        i->dir = d < 0 ? d + 360 : d;
    }
}

static void motion(Inst *i)
{
    i->xprev = i->x;
    i->yprev = i->y;
    if (i->friction != 0) {
        double sp = hypot(i->hspeed, i->vspeed);
        if (sp > 0) {
            double ns = sp - i->friction;
            if (ns < 0) ns = 0;
            i->hspeed *= ns / sp;
            i->vspeed *= ns / sp;
        }
    }
    if (i->gravity != 0) {
        double rad = i->gravity_dir * M_PI / 180;
        i->hspeed += i->gravity * cos(rad);
        i->vspeed -= i->gravity * sin(rad);
    }
    if (i->path >= 0 && i->path < R->g->npaths) {
        Path *p = &R->g->paths[i->path];
        if (p->length > 0) {
            i->path_pos += i->path_speed / (p->length * i->path_scale);
            bool ended = false;
            if (i->path_pos >= 1 || i->path_pos < 0) {
                switch (i->path_end) {
                case 1: i->path_pos = fmod(i->path_pos + 1, 1); break;
                case 2: i->path_pos = fmod(i->path_pos + 1, 1);
                        i->path_x0 = i->x; i->path_y0 = i->y; break;
                case 3: i->path_speed = -i->path_speed;
                        i->path_pos = i->path_pos < 0 ? 0 : 1; break;
                default: i->path_pos = i->path_pos < 0 ? 0 : 1; ended = true; break;
                }
                event_perform(i, i, EV_OTHER, 8);
            }
            /* position along the polyline */
            double want = i->path_pos * p->length, acc = 0;
            int segs = p->n - 1 + (p->closed ? 1 : 0);
            PathPt a, b;
            memcpy(&a, &p->pt[0], sizeof a);
            double px = a.x, py = a.y;
            for (int k = 1; k <= segs; k++) {
                memcpy(&a, &p->pt[(k - 1) % p->n], sizeof a);
                memcpy(&b, &p->pt[k % p->n], sizeof b);
                double sl = hypot(b.x - a.x, b.y - a.y);
                if (acc + sl >= want || k == segs) {
                    double t = sl > 0 ? (want - acc) / sl : 0;
                    if (t > 1) t = 1;
                    px = a.x + (b.x - a.x) * t;
                    py = a.y + (b.y - a.y) * t;
                    break;
                }
                acc += sl;
            }
            PathPt p0; memcpy(&p0, &p->pt[0], sizeof p0);
            i->x = i->path_x0 + (px - p0.x) * i->path_scale;
            i->y = i->path_y0 + (py - p0.y) * i->path_scale;
            if (ended) i->path = -1;
        }
    }
    if (i->friction != 0 || i->gravity != 0) inst_sync_polar(i);
    i->x += i->hspeed;
    i->y += i->vspeed;
}

static void bounds_events(Inst *i)
{
    double l, t, r, b;
    if (has_event(i->obj, EV_OTHER, 0) || has_event(i->obj, EV_OTHER, 1)) {
        inst_bbox(i, i->x, i->y, &l, &t, &r, &b);
        if (!inst_mask_sprite(i)) { l = r = i->x; t = b = i->y; }
        if (r < 0 || l > R->room_w || b < 0 || t > R->room_h)
            event_perform(i, i, EV_OTHER, 0);
        else if (l < 0 || r > R->room_w || t < 0 || b > R->room_h)
            event_perform(i, i, EV_OTHER, 1);
    }
    if (i->dead) return;
    if (has_event(i->obj, EV_OTHER, 40) || has_event(i->obj, EV_OTHER, 50)) {
        RoomView *v = &R->view[0];
        inst_bbox(i, i->x, i->y, &l, &t, &r, &b);
        if (!inst_mask_sprite(i)) { l = r = i->x; t = b = i->y; }
        double vl = v->xview, vt = v->yview, vr = vl + v->wview, vb = vt + v->hview;
        if (r < vl || l > vr || b < vt || t > vb)
            event_perform(i, i, EV_OTHER, 40);
        else if (l < vl || r > vr || t < vt || b > vb)
            event_perform(i, i, EV_OTHER, 50);
    }
}

static void collisions(Inst *a)
{
    Object *o = &R->g->objects[a->obj];
    (void)o;
    /* every collision event the object (or an ancestor) has */
    int obj = a->obj;
    for (int depth = 0; obj >= 0 && depth < 64; depth++) {
        Object *ob = &R->g->objects[obj];
        for (int k = 0; k < ob->nev[EV_COLLISION]; k++) {
            int target = ob->ev[EV_COLLISION][k].sub;
            /* only the nearest definition of this target runs */
            int owner = -1;
            find_event(a->obj, EV_COLLISION, target, &owner);
            if (owner != obj) continue;
            int n = R->ninst;
            for (int q = 0; q < n && !a->dead; q++) {
                Inst *b = R->inst[q];
                if (b == a || b->dead || !b->active || !object_is(b->obj, target)) continue;
                if (!inst_collide(a, a->x, a->y, b)) continue;
                if (a->solid || b->solid) {
                    a->x = a->xprev; a->y = a->yprev;
                }
                run_event_code(a, b, owner, EV_COLLISION, target,
                               ob->ev[EV_COLLISION][k].code);
            }
        }
        obj = ob->parent;
    }
}

static void animate(Inst *i)
{
    Game *g = R->g;
    if (i->sprite < 0 || i->sprite >= g->nsprites) return;
    int n = g->sprites[i->sprite].nframes;
    if (n <= 0) return;
    i->image_index += i->image_speed;
    if (i->image_index >= n) {
        i->image_index -= n;
        event_perform(i, i, EV_OTHER, 7);
    } else if (i->image_index < 0) {
        i->image_index += n;
        event_perform(i, i, EV_OTHER, 7);
    }
}

static void follow_view(void)
{
    for (int k = 0; k < VIEWS; k++) {
        RoomView *v = &R->view[k];
        if (!v->enabled || v->object < 0) continue;
        Inst *t = NULL;
        if (v->object >= 100000) t = inst_by_id(v->object);
        else for (int q = 0; q < R->ninst && !t; q++)
            if (!R->inst[q]->dead && object_is(R->inst[q]->obj, v->object)) t = R->inst[q];
        if (!t) continue;
        double x = v->xview, y = v->yview;
        if (t->x - x < v->hborder) x = t->x - v->hborder;
        if (x + v->wview - t->x < v->hborder) x = t->x + v->hborder - v->wview;
        if (t->y - y < v->vborder) y = t->y - v->vborder;
        if (y + v->hview - t->y < v->vborder) y = t->y + v->vborder - v->hview;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x + v->wview > R->room_w) x = R->room_w - v->wview;
        if (y + v->hview > R->room_h) y = R->room_h - v->hview;
        v->xview = (int)x;
        v->yview = (int)y;
    }
}

/* --------------------------------------------------------------- drawing */

static int depth_cmp(const void *a, const void *b)
{
    const Inst *x = *(Inst *const *)a, *y = *(Inst *const *)b;
    if (x->depth != y->depth) return y->depth - x->depth;
    return x->id - y->id;
}

static void draw_instances(void)
{
    int n = R->ninst;
    Inst **l = malloc((n ? n : 1) * sizeof(Inst *));
    int m = 0;
    for (int k = 0; k < n; k++)
        if (!R->inst[k]->dead && R->inst[k]->active && R->inst[k]->visible)
            l[m++] = R->inst[k];
    qsort(l, m, sizeof(Inst *), depth_cmp);
    /* tiles interleave by depth: draw each tile before the first instance
       that is nearer than it */
    int nt = R->ntiles;
    RoomTile **tl = malloc((nt ? nt : 1) * sizeof(RoomTile *));
    for (int k = 0; k < nt; k++) tl[k] = &R->tiles[k];
    for (int a = 1; a < nt; a++)          /* stable insertion sort by depth desc */
        for (int b = a; b > 0 && tl[b]->depth > tl[b - 1]->depth; b--) {
            RoomTile *t = tl[b]; tl[b] = tl[b - 1]; tl[b - 1] = t;
        }
    int ti = 0;
    for (int k = 0; k <= m; k++) {
        int d = k < m ? l[k]->depth : -0x7FFFFFFF;
        while (ti < nt && tl[ti]->depth >= d) {
            RoomTile *t = tl[ti++];
            if (t->bg < 0 || t->bg >= R->g->nbgs || !R->g->bgs[t->bg].tpag) continue;
            draw_part(R->g->bgs[t->bg].tpag, t->sx, t->sy, t->w, t->h, t->x, t->y,
                      t->scx, t->scy, t->color & 0xFFFFFF,
                      ((t->color >> 24) & 0xFF) / 255.0);
        }
        if (k == m) break;
        Inst *i = l[k];
        if (i->dead) continue;
        if (has_event(i->obj, EV_DRAW, 0))
            event_perform(i, i, EV_DRAW, 0);
        else if (i->sprite >= 0)
            draw_sprite(i->sprite, (int)floor(i->image_index), i->x, i->y,
                        i->xscale, i->yscale, i->angle, (uint32_t)i->blend, i->alpha);
    }
    free(tl);
    free(l);
}

static void draw_frame(void)
{
    Room *rm = R->cur;
    RoomView *v = &R->view[0];
    bool use_view = R->views_enabled && v->enabled;
    draw_ox = use_view ? -v->xview : 0;
    draw_oy = use_view ? -v->yview : 0;
    draw_clear(rm && rm->draw_bgcolor ? rm->bgcolor : 0);
    for (int k = 0; k < BGS; k++) {
        RoomBg *b = &R->bg[k];
        if (b->enabled && !b->foreground && b->bg >= 0)
            draw_background(b->bg, b->x, b->y, b->htiled, b->vtiled, R->bg_alpha[k]);
    }
    draw_instances();
    for (int k = 0; k < BGS; k++) {
        RoomBg *b = &R->bg[k];
        if (b->enabled && b->foreground && b->bg >= 0)
            draw_background(b->bg, b->x, b->y, b->htiled, b->vtiled, R->bg_alpha[k]);
    }
    /* Draw GUI: screen coordinates */
    draw_ox = draw_oy = 0;
    int n = R->ninst;
    for (int k = 0; k < n; k++) {
        Inst *i = R->inst[k];
        if (!i->dead && i->active && i->visible && has_event(i->obj, EV_DRAW, 64))
            event_perform(i, i, EV_DRAW, 64);
    }
}

/* ------------------------------------------------------------ frame loop */

typedef void (*PerInst)(Inst *);

static void each(PerInst fn)
{
    int n = R->ninst;
    for (int k = 0; k < n; k++) {
        Inst *i = R->inst[k];
        if (!i->dead && i->active) fn(i);
    }
}

static void ev_begin(Inst *i) { event_perform(i, i, EV_STEP, 1); }
static void ev_step(Inst *i) { event_perform(i, i, EV_STEP, 0); }
static void ev_end(Inst *i) { event_perform(i, i, EV_STEP, 2); }
static void ev_alarms(Inst *i)
{
    for (int a = 0; a < NALARM && !i->dead; a++) {
        if (i->alarm[a] < 0) continue;
        i->alarm[a] -= 1;
        if (i->alarm[a] <= 0) {
            i->alarm[a] = -1;
            event_perform(i, i, EV_ALARM, a);
        }
    }
}

void runtime_frame(void)
{
    each(ev_begin);
    each(ev_alarms);
    each(ev_step);
    each(motion);
    each(bounds_events);
    each(collisions);
    each(ev_end);
    each(animate);
    for (int k = 0; k < BGS; k++) {
        R->bg[k].x += R->bg[k].hspeed;
        R->bg[k].y += R->bg[k].vspeed;
    }
    follow_view();
    draw_frame();
    compact();
    memcpy(R->key_prev, R->key, sizeof R->key);
    R->frame++;
    if (R->restart) {
        R->restart = false;
        for (int k = 0; k < R->ninst; k++) R->inst[k]->dead = true;
        compact();
        load_room(0, true);
    } else if (R->pending_room >= 0) {
        change_room();
    }
}

int runtime_init(Game *g)
{
    R = calloc(1, sizeof(Runtime));
    R->g = g;
    R->next_id = 100000;
    R->pending_room = -1;
    R->globals = calloc(g->nvars, sizeof(Value));
    R->lives = 3;
    R->health = 100;
    R->draw_color = 0xFFFFFF;
    R->draw_alpha = 1;
    R->font = -1;
    R->rng = 0x9E3779B97F4A7C15ull;
    R->fb_w = g->win_w;
    R->fb_h = g->win_h;
    for (int i = 0; i < g->nrooms; i++) {
        Room *rm = &g->rooms[i];
        if ((rm->flags & 1) && rm->views[0].enabled) {
            R->fb_w = rm->views[0].wport;
            R->fb_h = rm->views[0].hport;
            break;
        }
    }
    draw_init();
    /* the first room's instances keep their ids above the placed ones */
    for (int i = 0; i < g->nrooms; i++)
        for (int k = 0; k < g->rooms[i].ninst; k++)
            if ((int)g->rooms[i].inst[k].id >= R->next_id)
                R->next_id = (int)g->rooms[i].inst[k].id + 1;
    load_room(0, true);
    return 0;
}

double gm_random(double n)
{
    R->rng ^= R->rng << 13;
    R->rng ^= R->rng >> 7;
    R->rng ^= R->rng << 17;
    return (double)(R->rng >> 11) / 9007199254740992.0 * n;
}
