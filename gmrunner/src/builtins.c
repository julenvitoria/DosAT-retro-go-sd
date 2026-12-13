/* Built-in variables and functions: the subset the game's FUNC/VARI chunks
 * actually name. Anything else is reported once by unimplemented(). */
#include "gm.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- variables */

enum {
    B_X, B_Y, B_XPREV, B_YPREV, B_XSTART, B_YSTART, B_HSPEED, B_VSPEED,
    B_SPEED, B_DIRECTION, B_FRICTION, B_GRAVITY, B_GRAVITY_DIR,
    B_SPRITE, B_IMAGE_INDEX, B_IMAGE_SPEED, B_XSCALE, B_YSCALE, B_ANGLE,
    B_ALPHA, B_BLEND, B_IMAGE_NUMBER, B_IMAGE_SINGLE, B_DEPTH, B_VISIBLE,
    B_SOLID, B_PERSISTENT, B_MASK, B_ALARM, B_OBJECT, B_ID, B_BBOX_L,
    B_BBOX_R, B_BBOX_T, B_BBOX_B, B_PATH_INDEX, B_PATH_POS, B_PATH_SPEED,
    B_PATH_SCALE, B_PATH_ORIENT, B_ROOM, B_ROOM_W, B_ROOM_H, B_ROOM_CAPTION,
    B_SCORE, B_LIVES, B_HEALTH, B_XVIEW, B_YVIEW, B_WVIEW, B_HVIEW, B_XPORT,
    B_YPORT, B_WPORT, B_HPORT, B_VOBJECT, B_HBORDER, B_VBORDER,
    B_BG_INDEX, B_BG_X, B_BG_Y, B_BG_HSPEED, B_BG_VSPEED, B_BG_VISIBLE,
    B_BG_HTILED, B_BG_ALPHA, B_LASTKEY, B_APP_SURFACE, B_SPRITE_W,
    B_SPRITE_H, B_N
};

static const char *bnames[B_N] = {
    "x", "y", "xprevious", "yprevious", "xstart", "ystart", "hspeed", "vspeed",
    "speed", "direction", "friction", "gravity", "gravity_direction",
    "sprite_index", "image_index", "image_speed", "image_xscale",
    "image_yscale", "image_angle", "image_alpha", "image_blend",
    "image_number", "image_single", "depth", "visible", "solid", "persistent",
    "mask_index", "alarm", "object_index", "id", "bbox_left", "bbox_right",
    "bbox_top", "bbox_bottom", "path_index", "path_position", "path_speed",
    "path_scale", "path_orientation", "room", "room_width", "room_height",
    "room_caption", "score", "lives", "health", "view_xview", "view_yview",
    "view_wview", "view_hview", "view_xport", "view_yport", "view_wport",
    "view_hport", "view_object", "view_hborder", "view_vborder",
    "background_index", "background_x", "background_y", "background_hspeed",
    "background_vspeed", "background_visible", "background_htiled",
    "background_alpha", "keyboard_lastkey", "application_surface",
    "sprite_width", "sprite_height",
};

int builtin_var_id(const char *name)
{
    for (int i = 0; i < B_N; i++)
        if (!strcmp(bnames[i], name)) return i;
    return -1;
}

static int image_number(const Inst *i)
{
    Game *g = R->g;
    return (i->sprite >= 0 && i->sprite < g->nsprites) ? g->sprites[i->sprite].nframes : 0;
}

Value builtin_get(Inst *i, int b, int ix, bool *handled)
{
    *handled = true;
    int vi = ix >= 0 && ix < VIEWS ? ix : 0;
    RoomView *v = &R->view[vi];
    RoomBg *bg = &R->bg[ix >= 0 && ix < BGS ? ix : 0];
    switch (b) {
    case B_ROOM: return v_real(R->room);
    case B_ROOM_W: return v_real(R->room_w);
    case B_ROOM_H: return v_real(R->room_h);
    case B_ROOM_CAPTION: return v_str(R->room_caption);
    case B_SCORE: return v_real(R->score);
    case B_LIVES: return v_real(R->lives);
    case B_HEALTH: return v_real(R->health);
    case B_XVIEW: return v_real(v->xview);
    case B_YVIEW: return v_real(v->yview);
    case B_WVIEW: return v_real(v->wview);
    case B_HVIEW: return v_real(v->hview);
    case B_XPORT: return v_real(v->xport);
    case B_YPORT: return v_real(v->yport);
    case B_WPORT: return v_real(v->wport);
    case B_HPORT: return v_real(v->hport);
    case B_VOBJECT: return v_real(v->object);
    case B_HBORDER: return v_real(v->hborder);
    case B_VBORDER: return v_real(v->vborder);
    case B_BG_INDEX: return v_real(bg->bg);
    case B_BG_X: return v_real(bg->x);
    case B_BG_Y: return v_real(bg->y);
    case B_BG_HSPEED: return v_real(bg->hspeed);
    case B_BG_VSPEED: return v_real(bg->vspeed);
    case B_BG_VISIBLE: return v_real(bg->enabled);
    case B_BG_HTILED: return v_real(bg->htiled);
    case B_BG_ALPHA: return v_real(R->bg_alpha[ix >= 0 && ix < BGS ? ix : 0]);
    case B_LASTKEY: return v_real(R->keyboard_lastkey);
    case B_APP_SURFACE: return v_real(-1);
    }
    if (!i) return v_real(0);
    double l, t, r, bo;
    switch (b) {
    case B_X: return v_real(i->x);
    case B_Y: return v_real(i->y);
    case B_XPREV: return v_real(i->xprev);
    case B_YPREV: return v_real(i->yprev);
    case B_XSTART: return v_real(i->xstart);
    case B_YSTART: return v_real(i->ystart);
    case B_HSPEED: return v_real(i->hspeed);
    case B_VSPEED: return v_real(i->vspeed);
    case B_SPEED: return v_real(i->speed);
    case B_DIRECTION: return v_real(i->dir);
    case B_FRICTION: return v_real(i->friction);
    case B_GRAVITY: return v_real(i->gravity);
    case B_GRAVITY_DIR: return v_real(i->gravity_dir);
    case B_SPRITE: return v_real(i->sprite);
    case B_IMAGE_INDEX: return v_real(i->image_index);
    case B_IMAGE_SPEED: return v_real(i->image_speed);
    case B_XSCALE: return v_real(i->xscale);
    case B_YSCALE: return v_real(i->yscale);
    case B_ANGLE: return v_real(i->angle);
    case B_ALPHA: return v_real(i->alpha);
    case B_BLEND: return v_real(i->blend);
    case B_IMAGE_NUMBER: return v_real(image_number(i));
    case B_IMAGE_SINGLE: return v_real(i->image_speed == 0 ? i->image_index : -1);
    case B_DEPTH: return v_real(i->depth);
    case B_VISIBLE: return v_real(i->visible);
    case B_SOLID: return v_real(i->solid);
    case B_PERSISTENT: return v_real(i->persistent);
    case B_MASK: return v_real(i->mask);
    case B_ALARM: return v_real(ix >= 0 && ix < NALARM ? i->alarm[ix] : -1);
    case B_OBJECT: return v_real(i->obj);
    case B_ID: return v_real(i->id);
    case B_BBOX_L: inst_bbox(i, i->x, i->y, &l, &t, &r, &bo); return v_real(floor(l));
    case B_BBOX_R: inst_bbox(i, i->x, i->y, &l, &t, &r, &bo); return v_real(ceil(r) - 1);
    case B_BBOX_T: inst_bbox(i, i->x, i->y, &l, &t, &r, &bo); return v_real(floor(t));
    case B_BBOX_B: inst_bbox(i, i->x, i->y, &l, &t, &r, &bo); return v_real(ceil(bo) - 1);
    case B_PATH_INDEX: return v_real(i->path);
    case B_PATH_POS: return v_real(i->path_pos);
    case B_PATH_SPEED: return v_real(i->path_speed);
    case B_PATH_SCALE: return v_real(i->path_scale);
    case B_PATH_ORIENT: return v_real(i->path_orient);
    case B_SPRITE_W: {
        Game *g = R->g;
        return v_real(i->sprite >= 0 ? g->sprites[i->sprite].w * i->xscale : 0);
    }
    case B_SPRITE_H: {
        Game *g = R->g;
        return v_real(i->sprite >= 0 ? g->sprites[i->sprite].h * i->yscale : 0);
    }
    }
    *handled = false;
    return v_real(0);
}

static void set_speed_dir(Inst *i, double sp, double dir)
{
    double rad = dir * M_PI / 180;
    i->speed = sp;
    i->dir = dir;
    i->hspeed = sp * cos(rad);
    i->vspeed = -sp * sin(rad);
    if (fabs(i->hspeed) < 1e-9) i->hspeed = 0;
    if (fabs(i->vspeed) < 1e-9) i->vspeed = 0;
}

bool builtin_set(Inst *i, int b, int ix, Value val)
{
    double x = v_num(val);
    int vi = ix >= 0 && ix < VIEWS ? ix : 0;
    RoomView *v = &R->view[vi];
    RoomBg *bg = &R->bg[ix >= 0 && ix < BGS ? ix : 0];
    switch (b) {
    case B_ROOM: room_goto((int)x); return true;
    case B_ROOM_CAPTION:
        snprintf(R->room_caption, sizeof R->room_caption, "%s", v_cstr(val));
        return true;
    case B_SCORE: R->score = x; return true;
    case B_LIVES: R->lives = x; return true;
    case B_HEALTH: R->health = x; return true;
    case B_XVIEW: v->xview = (int)x; return true;
    case B_YVIEW: v->yview = (int)x; return true;
    case B_WVIEW: v->wview = (int)x; return true;
    case B_HVIEW: v->hview = (int)x; return true;
    case B_XPORT: v->xport = (int)x; return true;
    case B_YPORT: v->yport = (int)x; return true;
    case B_WPORT: v->wport = (int)x; return true;
    case B_HPORT: v->hport = (int)x; return true;
    case B_VOBJECT: v->object = (int)x; return true;
    case B_HBORDER: v->hborder = (int)x; return true;
    case B_VBORDER: v->vborder = (int)x; return true;
    case B_BG_INDEX: bg->bg = (int)x; return true;
    case B_BG_X: bg->x = (int)x; return true;
    case B_BG_Y: bg->y = (int)x; return true;
    case B_BG_HSPEED: bg->hspeed = (int)x; return true;
    case B_BG_VSPEED: bg->vspeed = (int)x; return true;
    case B_BG_VISIBLE: bg->enabled = (int)x; return true;
    case B_BG_HTILED: bg->htiled = (int)x; return true;
    case B_BG_ALPHA: R->bg_alpha[ix >= 0 && ix < BGS ? ix : 0] = x; return true;
    case B_LASTKEY: R->keyboard_lastkey = (int)x; return true;
    case B_ROOM_W: case B_ROOM_H: case B_APP_SURFACE: return true;
    }
    if (!i) return b <= B_SPRITE_H;
    switch (b) {
    case B_X: i->x = x; return true;
    case B_Y: i->y = x; return true;
    case B_XPREV: i->xprev = x; return true;
    case B_YPREV: i->yprev = x; return true;
    case B_XSTART: i->xstart = x; return true;
    case B_YSTART: i->ystart = x; return true;
    case B_HSPEED: i->hspeed = x; inst_sync_polar(i); return true;
    case B_VSPEED: i->vspeed = x; inst_sync_polar(i); return true;
    case B_SPEED: set_speed_dir(i, x, i->dir); return true;
    case B_DIRECTION: set_speed_dir(i, i->speed, x); return true;
    case B_FRICTION: i->friction = x; return true;
    case B_GRAVITY: i->gravity = x; return true;
    case B_GRAVITY_DIR: i->gravity_dir = x; return true;
    case B_SPRITE:
        if ((int)x != i->sprite) i->image_index = 0;
        i->sprite = (int)x;
        return true;
    case B_IMAGE_INDEX: i->image_index = x; return true;
    case B_IMAGE_SPEED: i->image_speed = x; return true;
    case B_XSCALE: i->xscale = x; return true;
    case B_YSCALE: i->yscale = x; return true;
    case B_ANGLE: i->angle = x; return true;
    case B_ALPHA: i->alpha = x; return true;
    case B_BLEND: i->blend = (int)x; return true;
    case B_IMAGE_SINGLE:
        if (x >= 0) { i->image_index = x; i->image_speed = 0; }
        else i->image_speed = 1;
        return true;
    case B_DEPTH: i->depth = (int)x; return true;
    case B_VISIBLE: i->visible = v_truthy(val); return true;
    case B_SOLID: i->solid = v_truthy(val); return true;
    case B_PERSISTENT: i->persistent = v_truthy(val); return true;
    case B_MASK: i->mask = (int)x; return true;
    case B_ALARM: if (ix >= 0 && ix < NALARM) i->alarm[ix] = x; return true;
    case B_PATH_POS: i->path_pos = x; return true;
    case B_PATH_SPEED: i->path_speed = x; return true;
    case B_PATH_SCALE: i->path_scale = x; return true;
    case B_PATH_ORIENT: i->path_orient = x; return true;
    case B_IMAGE_NUMBER: case B_OBJECT: case B_ID: case B_BBOX_L: case B_BBOX_R:
    case B_BBOX_T: case B_BBOX_B: case B_PATH_INDEX: case B_SPRITE_W: case B_SPRITE_H:
        return true;
    }
    return false;
}

/* ------------------------------------------------------------- functions */

#define A(k) (k < argc ? argv[k] : v_real(0))
#define N(k) v_num(A(k))
#define FN(name) static Value f_##name(Inst *self, Inst *other, int argc, Value *argv)
#define UNUSED (void)self; (void)other; (void)argc; (void)argv

FN(instance_create)
{
    UNUSED;
    Inst *i = inst_create((int)N(2), N(0), N(1), true);
    return v_real(i ? i->id : -4);
}

FN(instance_destroy) { UNUSED; inst_destroy(self, true); return v_real(0); }
FN(action_kill_object) { UNUSED; inst_destroy(self, true); return v_real(0); }

FN(instance_change)
{
    UNUSED;
    if (!self) return v_real(0);
    int obj = (int)N(0);
    if (obj < 0 || obj >= R->g->nobjects) return v_real(0);
    if (v_truthy(A(1))) event_perform(self, self, EV_DESTROY, 0);
    Object *o = &R->g->objects[obj];
    self->obj = obj;
    self->sprite = o->sprite;
    self->mask = o->mask;
    self->depth = o->depth;
    self->visible = o->visible;
    self->solid = o->solid;
    self->persistent = o->persistent;
    if (v_truthy(A(1))) event_perform(self, self, EV_CREATE, 0);
    return v_real(0);
}

FN(instance_number)
{
    UNUSED;
    Inst **l;
    int n = target_list((int)N(0), self, other, &l);
    free(l);
    return v_real(n);
}

static Inst *nearest(double x, double y, int obj, bool furthest, Inst *self)
{
    Inst **l;
    int n = target_list(obj, self, NULL, &l);
    Inst *best = NULL;
    double bd = furthest ? -1 : 1e300;
    for (int k = 0; k < n; k++) {
        if (l[k] == self && n > 1) continue;
        double d = hypot(l[k]->x - x, l[k]->y - y);
        if (furthest ? d > bd : d < bd) { bd = d; best = l[k]; }
    }
    free(l);
    return best;
}

FN(instance_nearest)
{
    UNUSED;
    Inst *i = nearest(N(0), N(1), (int)N(2), false, NULL);
    return v_real(i ? i->id : -4);
}

FN(instance_furthest)
{
    UNUSED;
    Inst *i = nearest(N(0), N(1), (int)N(2), true, NULL);
    return v_real(i ? i->id : -4);
}

FN(instance_position)
{
    UNUSED;
    Inst **l;
    int n = target_list((int)N(2), self, other, &l);
    int r = -4;
    for (int k = 0; k < n && r == -4; k++)
        if (inst_point(l[k], N(0), N(1))) r = l[k]->id;
    free(l);
    return v_real(r);
}

static bool meeting(Inst *self, double x, double y, int obj, bool solid_only)
{
    if (!self) return false;
    Inst **l;
    int n = target_list(obj, self, NULL, &l);
    bool hit = false;
    for (int k = 0; k < n && !hit; k++) {
        if (l[k] == self) continue;
        if (solid_only && !l[k]->solid) continue;
        hit = inst_collide(self, x, y, l[k]);
    }
    free(l);
    return hit;
}

FN(place_meeting) { UNUSED; return v_real(meeting(self, N(0), N(1), (int)N(2), false)); }
FN(place_free) { UNUSED; return v_real(!meeting(self, N(0), N(1), -3, true)); }

FN(move_contact_solid)
{
    UNUSED;
    if (!self) return v_real(0);
    double dir = N(0) * M_PI / 180, max = N(1);
    if (max <= 0) max = 1000;
    double dx = cos(dir), dy = -sin(dir);
    if (meeting(self, self->x, self->y, -3, true)) return v_real(0);
    for (int k = 0; k < (int)max; k++) {
        if (meeting(self, self->x + dx, self->y + dy, -3, true)) break;
        self->x += dx;
        self->y += dy;
    }
    return v_real(0);
}

FN(move_outside_solid)
{
    UNUSED;
    if (!self) return v_real(0);
    double dir = N(0) * M_PI / 180, max = N(1);
    if (max <= 0) max = 1000;
    double dx = cos(dir), dy = -sin(dir);
    for (int k = 0; k < (int)max && meeting(self, self->x, self->y, -3, true); k++) {
        self->x += dx;
        self->y += dy;
    }
    return v_real(0);
}

FN(move_towards_point)
{
    UNUSED;
    if (!self) return v_real(0);
    double d = atan2(-(N(1) - self->y), N(0) - self->x);
    self->hspeed = N(2) * cos(d);
    self->vspeed = -N(2) * sin(d);
    inst_sync_polar(self);
    return v_real(0);
}

FN(action_reverse_xdir) { UNUSED; if (self) { self->hspeed = -self->hspeed; inst_sync_polar(self); } return v_real(0); }

FN(action_bounce)
{
    UNUSED;
    if (!self) return v_real(0);
    /* bounce against solids: reverse the component that collides */
    if (meeting(self, self->xprev + self->hspeed, self->yprev, -3, true))
        self->hspeed = -self->hspeed;
    if (meeting(self, self->xprev, self->yprev + self->vspeed, -3, true))
        self->vspeed = -self->vspeed;
    inst_sync_polar(self);
    return v_real(0);
}

FN(distance_to_point)
{
    UNUSED;
    if (!self) return v_real(0);
    double l, t, r, b;
    inst_bbox(self, self->x, self->y, &l, &t, &r, &b);
    double dx = N(0) < l ? l - N(0) : N(0) > r ? N(0) - r : 0;
    double dy = N(1) < t ? t - N(1) : N(1) > b ? N(1) - b : 0;
    return v_real(hypot(dx, dy));
}

FN(distance_to_object)
{
    UNUSED;
    if (!self) return v_real(0);
    Inst **l;
    int n = target_list((int)N(0), self, other, &l);
    double best = 1000000;
    double a1, b1, c1, d1;
    inst_bbox(self, self->x, self->y, &a1, &b1, &c1, &d1);
    for (int k = 0; k < n; k++) {
        if (l[k] == self) continue;
        double a2, b2, c2, d2;
        inst_bbox(l[k], l[k]->x, l[k]->y, &a2, &b2, &c2, &d2);
        double dx = a2 > c1 ? a2 - c1 : a1 > c2 ? a1 - c2 : 0;
        double dy = b2 > d1 ? b2 - d1 : b1 > d2 ? b1 - d2 : 0;
        double d = hypot(dx, dy);
        if (d < best) best = d;
    }
    free(l);
    return v_real(best);
}

FN(point_direction)
{
    UNUSED;
    double d = atan2(-(N(3) - N(1)), N(2) - N(0)) * 180 / M_PI;
    return v_real(d < 0 ? d + 360 : d);
}

FN(lengthdir_x) { UNUSED; return v_real(N(0) * cos(N(1) * M_PI / 180)); }
FN(lengthdir_y) { UNUSED; return v_real(-N(0) * sin(N(1) * M_PI / 180)); }

FN(instance_activate_object)
{
    UNUSED;
    int obj = (int)N(0);
    for (int k = 0; k < R->ninst; k++) {
        Inst *i = R->inst[k];
        if (!i->dead && (obj == -3 || (obj >= 100000 ? i->id == obj : object_is(i->obj, obj))))
            i->active = true;
    }
    return v_real(0);
}

FN(instance_deactivate_object)
{
    UNUSED;
    int obj = (int)N(0);
    for (int k = 0; k < R->ninst; k++) {
        Inst *i = R->inst[k];
        if (!i->dead && (obj == -3 || (obj >= 100000 ? i->id == obj : object_is(i->obj, obj))))
            i->active = false;
    }
    return v_real(0);
}

FN(instance_activate_all)
{
    UNUSED;
    for (int k = 0; k < R->ninst; k++) R->inst[k]->active = true;
    return v_real(0);
}

FN(instance_deactivate_all)
{
    UNUSED;
    bool notme = v_truthy(A(0));
    for (int k = 0; k < R->ninst; k++)
        if (!(notme && R->inst[k] == self)) R->inst[k]->active = false;
    return v_real(0);
}

FN(instance_activate_region)
{
    UNUSED;
    double l = N(0), t = N(1), r = l + N(2), b = t + N(3);
    bool inside = v_truthy(A(4));
    for (int k = 0; k < R->ninst; k++) {
        Inst *i = R->inst[k];
        bool in = i->x >= l && i->x < r && i->y >= t && i->y < b;
        if (in == inside) i->active = true;
    }
    return v_real(0);
}

FN(event_user) { UNUSED; event_perform(self, other, EV_OTHER, 10 + (int)N(0)); return v_real(0); }
FN(event_perform) { UNUSED; event_perform(self, other, (int)N(0), (int)N(1)); return v_real(0); }
FN(event_inherited) { UNUSED; event_inherited(self, other); return v_real(0); }
FN(action_inherited) { UNUSED; event_inherited(self, other); return v_real(0); }

FN(script_execute)
{
    UNUSED;
    int s = (int)N(0);
    if (s < 0 || s >= R->g->nscripts) return v_real(0);
    return vm_run(R->g->script_code[s], self, other, argc - 1, argv + 1);
}

FN(action_if) { UNUSED; return v_real(v_truthy(A(0))); }

FN(action_if_variable)
{
    UNUSED;
    double a = N(0), b = N(1);
    int op = (int)N(2);
    bool eq = fabs(a - b) < 1e-5;
    bool r = op == 0 ? eq : op == 1 ? (a < b && !eq) : op == 2 ? (a > b && !eq)
           : op == 3 ? (a < b || eq) : op == 4 ? (a > b || eq) : !eq;
    return v_real(r);
}

FN(action_set_alarm)
{
    UNUSED;
    int a = (int)N(1);
    if (self && a >= 0 && a < NALARM) self->alarm[a] = N(0);
    return v_real(0);
}

FN(path_start)
{
    UNUSED;
    if (!self) return v_real(0);
    self->path = (int)N(0);
    self->path_speed = N(1);
    self->path_end = (int)N(2);
    self->path_pos = 0;
    if (self->path >= 0 && self->path < R->g->npaths && v_truthy(A(3))) {
        PathPt p0;
        memcpy(&p0, &R->g->paths[self->path].pt[0], sizeof p0);
        self->path_x0 = p0.x;
        self->path_y0 = p0.y;
    } else {
        self->path_x0 = self->x;
        self->path_y0 = self->y;
    }
    return v_real(0);
}

FN(path_end) { UNUSED; if (self) self->path = -1; return v_real(0); }

FN(room_goto) { UNUSED; room_goto((int)N(0)); return v_real(0); }
FN(room_goto_next) { UNUSED; room_goto(R->room + 1); return v_real(0); }
FN(room_next) { UNUSED; int r = (int)N(0) + 1; return v_real(r < R->g->nrooms ? r : -1); }
FN(room_previous) { UNUSED; return v_real(N(0) > 0 ? N(0) - 1 : -1); }
FN(game_end) { UNUSED; R->quit = true; return v_real(0); }
FN(game_restart) { UNUSED; R->restart = true; return v_real(0); }

/* math */
FN(random) { UNUSED; return v_real(gm_random(N(0))); }
FN(floor) { UNUSED; return v_real(floor(N(0))); }
FN(ceil) { UNUSED; return v_real(ceil(N(0))); }
FN(round) { UNUSED; return v_real(nearbyint(N(0))); }
FN(abs) { UNUSED; return v_real(fabs(N(0))); }
FN(sign) { UNUSED; double x = N(0); return v_real(x > 0 ? 1 : x < 0 ? -1 : 0); }
FN(frac) { UNUSED; double x = N(0); return v_real(x - trunc(x)); }

/* strings */
FN(string) { UNUSED; return v_tostring(A(0)); }
FN(string_length)
{
    UNUSED;
    Value s = v_tostring(A(0));
    int n = s.t == V_STR ? s.s->len : 0;
    v_dec(s);
    return v_real(n);
}
FN(string_copy)
{
    UNUSED;
    Value s = v_tostring(A(0));
    int len = s.t == V_STR ? s.s->len : 0;
    int idx = (int)N(1) - 1, cnt = (int)N(2);
    if (idx < 0) idx = 0;
    if (idx > len) idx = len;
    if (cnt < 0) cnt = 0;
    if (idx + cnt > len) cnt = len - idx;
    Value r = v_strn(v_cstr(s) + idx, cnt);
    v_dec(s);
    return r;
}
FN(array_length_1d)
{
    UNUSED;
    Value a = A(0);
    if (a.t != V_ARR || a.a->nrows == 0) return v_real(0);
    return v_real(a.a->rows[0].n);
}

/* input */
static int key_of(Value v) { int k = (int)v_num(v); return k & 0xFF; }
FN(keyboard_check) { UNUSED; return v_real(R->key[key_of(A(0))]); }
FN(keyboard_check_direct) { UNUSED; return v_real(R->key[key_of(A(0))]); }
FN(keyboard_check_pressed)
{
    UNUSED;
    int k = key_of(A(0));
    if (k == 1) {                       /* vk_anykey */
        for (int q = 2; q < 256; q++) if (R->key[q] && !R->key_prev[q]) return v_real(1);
        return v_real(0);
    }
    return v_real(R->key[k] && !R->key_prev[k]);
}
FN(keyboard_check_released) { UNUSED; int k = key_of(A(0)); return v_real(!R->key[k] && R->key_prev[k]); }
FN(gamepad_button_check) { UNUSED; return v_real(0); }
FN(gamepad_button_check_pressed) { UNUSED; return v_real(0); }
FN(gamepad_button_check_released) { UNUSED; return v_real(0); }
FN(gamepad_axis_value) { UNUSED; return v_real(0); }
FN(gamepad_get_device_count) { UNUSED; return v_real(0); }
FN(gamepad_is_connected) { UNUSED; return v_real(0); }

/* sound: no output in the prototype, but a sound plays for its real length
   so that audio_is_playing() answers what the game waits on */
static double now_s(void) { return (double)R->frame / 60.0; }
FN(audio_play_sound)
{
    UNUSED;
    int s = (int)N(0);
    if (s < 0 || s >= R->g->nsounds) return v_real(-1);
    bool loop = v_truthy(A(2));
    int h = ++R->next_handle;
    if (R->nplaying < 64) {
        R->playing[R->nplaying].handle = h;
        R->playing[R->nplaying].sound = s;
        R->playing[R->nplaying].until = loop ? 1e30 : now_s() + R->g->sounds[s].seconds;
        R->nplaying++;
    }
    return v_real(h);
}
FN(sound_play) { UNUSED; Value a[3] = { A(0), v_real(0), v_real(0) }; return f_audio_play_sound(self, other, 3, a); }
static void drop_sounds(int which)
{
    int n = 0;
    for (int k = 0; k < R->nplaying; k++) {
        bool match = which < 0 || R->playing[k].handle == which || R->playing[k].sound == which;
        if (!match && R->playing[k].until > now_s()) R->playing[n++] = R->playing[k];
    }
    R->nplaying = n;
}
FN(audio_stop_sound) { UNUSED; drop_sounds((int)N(0)); return v_real(0); }
FN(audio_stop_all) { UNUSED; drop_sounds(-1); return v_real(0); }
FN(audio_is_playing)
{
    UNUSED;
    int w = (int)N(0);
    for (int k = 0; k < R->nplaying; k++)
        if ((R->playing[k].handle == w || R->playing[k].sound == w) && R->playing[k].until > now_s())
            return v_real(1);
    return v_real(0);
}
FN(audio_pause_all) { UNUSED; return v_real(0); }
FN(audio_resume_all) { UNUSED; return v_real(0); }

/* ini: in memory, one file at a time */
static struct { char key[96]; double v; } ini[256];
static int nini;
static double *ini_slot(const char *sec, const char *key, bool make)
{
    char k[96];
    snprintf(k, sizeof k, "%s/%s", sec, key);
    for (int i = 0; i < nini; i++) if (!strcmp(ini[i].key, k)) return &ini[i].v;
    if (!make || nini >= 256) return NULL;
    snprintf(ini[nini].key, sizeof ini[nini].key, "%s", k);
    ini[nini].v = 0;
    return &ini[nini++].v;
}
FN(ini_open) { UNUSED; return v_real(0); }
FN(ini_close) { UNUSED; return v_real(0); }
FN(ini_read_real)
{
    UNUSED;
    double *p = ini_slot(v_cstr(A(0)), v_cstr(A(1)), false);
    return v_real(p ? *p : N(2));
}
FN(ini_write_real)
{
    UNUSED;
    double *p = ini_slot(v_cstr(A(0)), v_cstr(A(1)), true);
    if (p) *p = N(2);
    return v_real(0);
}

/* window / display */
FN(display_get_width) { UNUSED; return v_real(R->fb_w); }
FN(display_get_height) { UNUSED; return v_real(R->fb_h); }
FN(window_set_fullscreen) { UNUSED; return v_real(0); }
FN(window_get_fullscreen) { UNUSED; return v_real(0); }
FN(display_set_gui_size) { UNUSED; return v_real(0); }
FN(texture_set_interpolation) { UNUSED; return v_real(0); }
FN(application_surface_draw_enable) { UNUSED; return v_real(0); }

/* drawing */
static uint32_t col(Value v) { return (uint32_t)v_num(v) & 0xFFFFFF; }
static int subimg(Inst *self, Value v)
{
    double s = v_num(v);
    if (s < 0 && self) s = self->image_index;
    return (int)floor(s);
}
FN(draw_sprite)
{
    UNUSED;
    draw_sprite((int)N(0), subimg(self, A(1)), N(2), N(3), 1, 1, 0, 0xFFFFFF, R->draw_alpha);
    return v_real(0);
}
FN(draw_sprite_ext)
{
    UNUSED;
    draw_sprite((int)N(0), subimg(self, A(1)), N(2), N(3), N(4), N(5), N(6), col(A(7)), N(8));
    return v_real(0);
}
FN(draw_sprite_stretched)
{
    UNUSED;
    int s = (int)N(0);
    if (s < 0 || s >= R->g->nsprites) return v_real(0);
    const Sprite *sp = &R->g->sprites[s];
    double xs = sp->w ? N(4) / sp->w : 1, ys = sp->h ? N(5) / sp->h : 1;
    draw_sprite(s, subimg(self, A(1)), N(2) + sp->ox * xs, N(3) + sp->oy * ys, xs, ys, 0,
                0xFFFFFF, R->draw_alpha);
    return v_real(0);
}
FN(draw_sprite_tiled)
{
    UNUSED;
    int s = (int)N(0);
    if (s < 0 || s >= R->g->nsprites) return v_real(0);
    const Sprite *sp = &R->g->sprites[s];
    if (sp->w <= 0 || sp->h <= 0) return v_real(0);
    double x0 = fmod(N(2), sp->w) - sp->w, y0 = fmod(N(3), sp->h) - sp->h;
    double vx = -draw_ox, vy = -draw_oy;
    x0 += floor(vx / sp->w) * sp->w;
    y0 += floor(vy / sp->h) * sp->h;
    for (double y = y0; y < vy + R->fb_h + sp->h; y += sp->h)
        for (double x = x0; x < vx + R->fb_w + sp->w; x += sp->w)
            draw_sprite(s, subimg(self, A(1)), x + sp->ox, y + sp->oy, 1, 1, 0, 0xFFFFFF, R->draw_alpha);
    return v_real(0);
}
FN(draw_sprite_tiled_ext) { return f_draw_sprite_tiled(self, other, argc, argv); }
FN(draw_self)
{
    UNUSED;
    if (self && self->sprite >= 0)
        draw_sprite(self->sprite, (int)floor(self->image_index), self->x, self->y,
                    self->xscale, self->yscale, self->angle, (uint32_t)self->blend, self->alpha);
    return v_real(0);
}
FN(draw_background) { UNUSED; draw_background((int)N(0), N(1), N(2), false, false, 1); return v_real(0); }
FN(draw_background_tiled) { UNUSED; draw_background((int)N(0), N(1), N(2), true, true, 1); return v_real(0); }
FN(draw_background_tiled_ext) { UNUSED; draw_background((int)N(0), N(1), N(2), true, true, N(6)); return v_real(0); }
FN(draw_set_color) { UNUSED; R->draw_color = col(A(0)); return v_real(0); }
FN(draw_set_halign) { UNUSED; R->halign = (int)N(0); return v_real(0); }
FN(draw_set_font) { UNUSED; R->font = (int)N(0); return v_real(0); }
FN(draw_text)
{
    UNUSED;
    Value s = v_tostring(A(2));
    draw_text(N(0), N(1), v_cstr(s));
    v_dec(s);
    return v_real(0);
}
FN(make_color_rgb) { UNUSED; return v_real((double)(((int)N(0) & 255) | (((int)N(1) & 255) << 8) | (((int)N(2) & 255) << 16))); }
FN(font_add_sprite)
{
    UNUSED;
    if (R->nfonts >= 16) return v_real(-1);
    Font *f = &R->fonts[R->nfonts];
    f->sprite = (int)N(0);
    f->first = (int)N(1);
    f->prop = v_truthy(A(2));
    f->sep = (int)N(3);
    return v_real(R->nfonts++);
}
FN(draw_surface_stretched) { UNUSED; return v_real(0); }
FN(draw_surface_stretched_ext) { UNUSED; return v_real(0); }

/* tiles */
FN(tile_layer_delete)
{
    UNUSED;
    int d = (int)N(0), n = 0;
    for (int k = 0; k < R->ntiles; k++)
        if (R->tiles[k].depth != d) R->tiles[n++] = R->tiles[k];
    R->ntiles = n;
    return v_real(0);
}
FN(tile_layer_depth)
{
    UNUSED;
    int d = (int)N(0), nd = (int)N(1);
    for (int k = 0; k < R->ntiles; k++) if (R->tiles[k].depth == d) R->tiles[k].depth = nd;
    return v_real(0);
}
FN(tile_layer_shift)
{
    UNUSED;
    int d = (int)N(0);
    for (int k = 0; k < R->ntiles; k++)
        if (R->tiles[k].depth == d) { R->tiles[k].x += (int)N(1); R->tiles[k].y += (int)N(2); }
    return v_real(0);
}
FN(tile_layer_delete_at)
{
    UNUSED;
    int d = (int)N(0), n = 0;
    double x = N(1), y = N(2);
    for (int k = 0; k < R->ntiles; k++) {
        RoomTile *t = &R->tiles[k];
        bool hit = t->depth == d && x >= t->x && x < t->x + t->w * t->scx &&
                   y >= t->y && y < t->y + t->h * t->scy;
        if (!hit) R->tiles[n++] = *t;
    }
    R->ntiles = n;
    return v_real(0);
}

static const struct { const char *name; BuiltinFn fn; } table[] = {
#define E(n) { #n, f_##n }
    E(instance_create), E(instance_destroy), E(action_kill_object), E(instance_change),
    E(instance_number), E(instance_nearest), E(instance_furthest), E(instance_position),
    E(place_meeting), E(place_free), E(move_contact_solid), E(move_outside_solid),
    E(move_towards_point), E(action_reverse_xdir), E(action_bounce), E(distance_to_point),
    E(distance_to_object), E(point_direction), E(lengthdir_x), E(lengthdir_y),
    E(instance_activate_object), E(instance_deactivate_object), E(instance_activate_all),
    E(instance_deactivate_all), E(instance_activate_region), E(event_user), E(event_perform),
    E(event_inherited), E(action_inherited), E(script_execute), E(action_if),
    E(action_if_variable), E(action_set_alarm), E(path_start), E(path_end), E(room_goto),
    E(room_goto_next), E(room_next), E(room_previous), E(game_end), E(game_restart),
    E(random), E(floor), E(ceil), E(round), E(abs), E(sign), E(frac), E(string),
    E(string_length), E(string_copy), E(array_length_1d), E(keyboard_check),
    E(keyboard_check_direct), E(keyboard_check_pressed), E(keyboard_check_released),
    E(gamepad_button_check), E(gamepad_button_check_pressed), E(gamepad_button_check_released),
    E(gamepad_axis_value), E(gamepad_get_device_count), E(gamepad_is_connected),
    E(audio_play_sound), E(sound_play), E(audio_stop_sound), E(audio_stop_all),
    E(audio_is_playing), E(audio_pause_all), E(audio_resume_all), E(ini_open), E(ini_close),
    E(ini_read_real), E(ini_write_real), E(display_get_width), E(display_get_height),
    E(window_set_fullscreen), E(window_get_fullscreen), E(display_set_gui_size),
    E(texture_set_interpolation), E(application_surface_draw_enable), E(draw_sprite),
    E(draw_sprite_ext), E(draw_sprite_stretched), E(draw_sprite_tiled), E(draw_sprite_tiled_ext),
    E(draw_self), E(draw_background), E(draw_background_tiled), E(draw_background_tiled_ext),
    E(draw_set_color), E(draw_set_halign), E(draw_set_font), E(draw_text), E(make_color_rgb),
    E(font_add_sprite), E(draw_surface_stretched), E(draw_surface_stretched_ext),
    E(tile_layer_delete), E(tile_layer_depth), E(tile_layer_shift), E(tile_layer_delete_at),
#undef E
};

BuiltinFn builtin_fn(const char *name)
{
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (!strcmp(table[i].name, name)) return table[i].fn;
    return NULL;
}
