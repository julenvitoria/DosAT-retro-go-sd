#!/usr/bin/env python3
"""Render a room of a GameMaker Studio 1.x data.win in its INITIAL state.

No code runs: background colour, background layers, tiles and every placed
instance's sprite (frame 0, at its origin) are drawn in depth order. It is the
visual check that gmwin.py reads sprites, texture pages, tiles and rooms
correctly, and the oracle the C runner's first frame is compared with.

    python3 gmrunner/tools/render_room.py DATA.WIN level_1_1 out.png
    python3 gmrunner/tools/render_room.py DATA.WIN 6 out.png --view
"""

import argparse
import io
import os
import sys

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gmwin import DataWin  # noqa: E402


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("data_win")
    p.add_argument("room", help="room name or index")
    p.add_argument("out")
    p.add_argument("--view", action="store_true",
                   help="crop to the room's first enabled view")
    a = p.parse_args()

    w = DataWin(a.data_win)
    rooms = {r.name: k for k, r in enumerate(w.rooms)}
    ri = int(a.room) if a.room.isdigit() else rooms[a.room]
    room = w.rooms[ri]

    pages = [Image.open(io.BytesIO(w.d[png:])).convert("RGBA")
             for png, _, _ in w.textures]

    def tpag_image(t):
        im = pages[t.page].crop((t.src_x, t.src_y,
                                 t.src_x + t.src_w, t.src_y + t.src_h))
        if (t.src_w, t.src_h) != (t.tgt_w, t.tgt_h):
            im = im.resize((t.tgt_w, t.tgt_h), Image.NEAREST)
        full = Image.new("RGBA", (t.bound_w, t.bound_h))
        full.paste(im, (t.tgt_x, t.tgt_y))
        return full

    c = room.bg_color
    canvas = Image.new("RGBA", (room.width, room.height),
                       (c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF, 255)
                       if room.draw_bg_color else (0, 0, 0, 255))

    def draw_layer(b):
        img = tpag_image(w.backgrounds[b.bg].tpag)
        xs = range(b.x % img.width - img.width, room.width, img.width) \
            if b.tile_x else [b.x]
        ys = range(b.y % img.height - img.height, room.height, img.height) \
            if b.tile_y else [b.y]
        for y in ys:
            for x in xs:
                canvas.alpha_composite(img, (x, y)) if x >= 0 and y >= 0 \
                    else canvas.paste(img, (x, y), img)

    for b in room.backgrounds:
        if b.enabled and not b.foreground and b.bg >= 0:
            draw_layer(b)

    # tiles and instances share one depth order: larger depth is further back
    items = []
    for t in room.tiles:
        items.append((t.depth, 0, t))
    for q in room.instances:
        o = w.objects[q.obj]
        if o.visible and o.sprite >= 0:
            items.append((o.depth, 1, q))
    items.sort(key=lambda e: -e[0])
    for _, kind, it in items:
        if kind == 0:
            bimg = tpag_image(w.backgrounds[it.bg].tpag)
            im = bimg.crop((it.src_x, it.src_y,
                            it.src_x + it.w, it.src_y + it.h))
            if (it.scale_x, it.scale_y) != (1.0, 1.0):
                im = im.resize((max(1, int(it.w * abs(it.scale_x))),
                                max(1, int(it.h * abs(it.scale_y)))),
                               Image.NEAREST)
            canvas.paste(im, (it.x, it.y), im)
        else:
            s = w.sprites[w.objects[it.obj].sprite]
            if not s.frames:
                continue
            im = tpag_image(s.frames[0])
            sx, sy = it.scale_x, it.scale_y
            ox, oy = s.origin_x, s.origin_y
            if (sx, sy) != (1.0, 1.0):
                im = im.resize((max(1, int(im.width * abs(sx))),
                                max(1, int(im.height * abs(sy)))),
                               Image.NEAREST)
                if sx < 0:
                    im = im.transpose(Image.FLIP_LEFT_RIGHT)
                if sy < 0:
                    im = im.transpose(Image.FLIP_TOP_BOTTOM)
                ox, oy = int(ox * abs(sx)), int(oy * abs(sy))
            canvas.paste(im, (it.x - ox, it.y - oy), im)

    for b in room.backgrounds:
        if b.enabled and b.foreground and b.bg >= 0:
            draw_layer(b)

    if a.view:
        v = next((v for v in room.views if v.enabled), None)
        if v:
            canvas = canvas.crop((v.view_x, v.view_y,
                                  v.view_x + v.view_w, v.view_y + v.view_h))
    canvas.convert("RGB").save(a.out)
    print(f"{room.name}: {room.width}x{room.height}, {len(room.tiles)} tiles, "
          f"{len(room.instances)} instances -> {a.out}")


if __name__ == "__main__":
    main()
