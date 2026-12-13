/* Software renderer into an RGBA framebuffer of the view's size.
 *
 * The PC prototype decodes the game's texture pages with stb_image and keeps
 * them whole; the Game & Watch port will read pre-converted sprites instead.
 * Pixels are packed R | G<<8 | B<<16 | A<<24, the byte order stb uses.
 * Rotation is not implemented yet: a rotated sprite draws unrotated and is
 * reported once.
 */
#include "gm.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "../third_party/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb_image_write.h"

double draw_ox, draw_oy;

void draw_init(void)
{
    Game *g = R->g;
    R->fb = calloc((size_t)R->fb_w * R->fb_h, 4);
    R->pages = calloc(g->ntex ? g->ntex : 1, sizeof(uint32_t *));
    R->page_w = calloc(g->ntex ? g->ntex : 1, sizeof(int));
    R->page_h = calloc(g->ntex ? g->ntex : 1, sizeof(int));
    for (int i = 0; i < g->ntex; i++) {
        int w, h, n;
        R->pages[i] = (uint32_t *)stbi_load_from_memory(g->tex_png[i],
                          (int)g->tex_png_len[i], &w, &h, &n, 4);
        R->page_w[i] = w;
        R->page_h[i] = h;
        if (!R->pages[i]) fprintf(stderr, "texture %d: %s\n", i, stbi_failure_reason());
    }
}

void draw_clear(uint32_t bgr)
{
    uint32_t c = (bgr & 0xFFFFFF) | 0xFF000000u;
    for (int k = 0; k < R->fb_w * R->fb_h; k++) R->fb[k] = c;
}

static inline void plot(int x, int y, uint32_t src, uint32_t tint, double alpha)
{
    if ((unsigned)x >= (unsigned)R->fb_w || (unsigned)y >= (unsigned)R->fb_h) return;
    int a = (int)(((src >> 24) & 0xFF) * alpha);
    if (a <= 0) return;
    int r = src & 0xFF, g = (src >> 8) & 0xFF, b = (src >> 16) & 0xFF;
    if ((tint & 0xFFFFFF) != 0xFFFFFF) {
        r = r * (tint & 0xFF) / 255;
        g = g * ((tint >> 8) & 0xFF) / 255;
        b = b * ((tint >> 16) & 0xFF) / 255;
    }
    uint32_t *d = &R->fb[y * R->fb_w + x];
    if (a >= 255) { *d = (uint32_t)r | g << 8 | b << 16 | 0xFF000000u; return; }
    int dr = *d & 0xFF, dg = (*d >> 8) & 0xFF, db = (*d >> 16) & 0xFF;
    dr += (r - dr) * a / 255;
    dg += (g - dg) * a / 255;
    db += (b - db) * a / 255;
    *d = (uint32_t)dr | dg << 8 | db << 16 | 0xFF000000u;
}

/* Draw the rectangle (sx,sy,sw,sh) of a texture-page entry's FULL bounds
   (bw x bh, of which only tw x th at tx,ty is stored) at room position x,y,
   scaled. The caller has already applied the sprite origin. */
void draw_part(const Tpag *t, int sx, int sy, int sw, int sh, double x, double y,
               double xs, double ys, uint32_t blend, double alpha)
{
    if (!t || t->page >= R->g->ntex || !R->pages[t->page] || xs == 0 || ys == 0) return;
    const uint32_t *pg = R->pages[t->page];
    int pw = R->page_w[t->page];
    double X0 = x + draw_ox, Y0 = y + draw_oy;
    double X1 = X0 + sw * xs, Y1 = Y0 + sh * ys;
    int dx0 = (int)floor(fmin(X0, X1)), dx1 = (int)ceil(fmax(X0, X1));
    int dy0 = (int)floor(fmin(Y0, Y1)), dy1 = (int)ceil(fmax(Y0, Y1));
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > R->fb_w) dx1 = R->fb_w;
    if (dy1 > R->fb_h) dy1 = R->fb_h;
    for (int Y = dy0; Y < dy1; Y++) {
        double v = (Y + 0.5 - Y0) / ys;
        if (v < 0 || v >= sh) continue;
        int by = sy + (int)v;                     /* in the bounds */
        int ty = by - t->ty;
        if (ty < 0 || ty >= t->th) continue;
        int py = t->sy + ty * t->sh / t->th;
        for (int X = dx0; X < dx1; X++) {
            double u = (X + 0.5 - X0) / xs;
            if (u < 0 || u >= sw) continue;
            int bx = sx + (int)u;
            int tx = bx - t->tx;
            if (tx < 0 || tx >= t->tw) continue;
            int px = t->sx + tx * t->sw / t->tw;
            plot(X, Y, pg[py * pw + px], blend, alpha);
        }
    }
}

void draw_sprite(int spr, int frame, double x, double y, double xs, double ys,
                 double angle, uint32_t blend, double alpha)
{
    Game *g = R->g;
    if (spr < 0 || spr >= g->nsprites) return;
    const Sprite *s = &g->sprites[spr];
    if (s->nframes <= 0) return;
    frame = ((frame % s->nframes) + s->nframes) % s->nframes;
    if (angle != 0 && fmod(angle, 360) != 0) unimplemented("rotated sprites");
    const Tpag *t = s->frames[frame];
    if (!t) return;
    draw_part(t, 0, 0, t->bw, t->bh, x - s->ox * xs, y - s->oy * ys, xs, ys,
              blend, alpha * R->draw_alpha);
}

void draw_background(int bg, double x, double y, bool htile, bool vtile, double alpha)
{
    Game *g = R->g;
    if (bg < 0 || bg >= g->nbgs || !g->bgs[bg].tpag) return;
    const Tpag *t = g->bgs[bg].tpag;
    int w = t->bw, h = t->bh;
    if (w <= 0 || h <= 0) return;
    double vx = -draw_ox, vy = -draw_oy;
    double x0 = x, y0 = y, x1 = x + 1, y1 = y + 1;
    if (htile) { x0 = x - ceil((x - vx) / w) * w; x1 = vx + R->fb_w; }
    if (vtile) { y0 = y - ceil((y - vy) / h) * h; y1 = vy + R->fb_h; }
    for (double yy = y0; yy < y1; yy += h)
        for (double xx = x0; xx < x1; xx += w)
            draw_part(t, 0, 0, w, h, xx, yy, 1, 1, 0xFFFFFF, alpha);
}

void draw_rect(double x1, double y1, double x2, double y2, uint32_t c, double alpha)
{
    for (int y = (int)(y1 + draw_oy); y <= (int)(y2 + draw_oy); y++)
        for (int x = (int)(x1 + draw_ox); x <= (int)(x2 + draw_ox); x++)
            plot(x, y, (c & 0xFFFFFF) | 0xFF000000u, 0xFFFFFF, alpha);
}

/* Sprite fonts (font_add_sprite): character c is frame c - first. '#' is a
   line break in GMS1 strings. A proportional font advances by the stored
   width of the glyph's image, a monospaced one by the sprite width. */
static int glyph_adv(const Font *f, const Sprite *s, int c)
{
    int fr = c - f->first;
    if (c == ' ' && f->prop) return s->w / 2 + f->sep;
    if (fr < 0 || fr >= s->nframes || !s->frames[fr]) return s->w + f->sep;
    return (f->prop ? s->frames[fr]->tw : s->w) + f->sep;
}

void draw_text(double x, double y, const char *str)
{
    if (R->font < 0 || R->font >= R->nfonts) { unimplemented("draw_text without a sprite font"); return; }
    const Font *f = &R->fonts[R->font];
    if (f->sprite < 0 || f->sprite >= R->g->nsprites) return;
    const Sprite *s = &R->g->sprites[f->sprite];
    const char *line = str;
    double cy = y;
    for (;;) {
        const char *e = line;
        while (*e && *e != '#') e++;
        int w = 0;
        for (const char *p = line; p < e; p++) w += glyph_adv(f, s, (unsigned char)*p);
        double cx = R->halign == 1 ? x - w / 2.0 : R->halign == 2 ? x - w : x;
        for (const char *p = line; p < e; p++) {
            int c = (unsigned char)*p;
            int fr = c - f->first;
            if (fr >= 0 && fr < s->nframes && s->frames[fr]) {
                const Tpag *t = s->frames[fr];
                double gx = f->prop ? cx - t->tx : cx;
                draw_part(t, 0, 0, t->bw, t->bh, gx, cy, 1, 1, R->draw_color, R->draw_alpha);
            }
            cx += glyph_adv(f, s, c);
        }
        if (!*e) break;
        line = e + 1;
        cy += s->h;
    }
}

int fb_write_png(const char *path)
{
    return stbi_write_png(path, R->fb_w, R->fb_h, 4, R->fb, R->fb_w * 4) ? 0 : -1;
}
