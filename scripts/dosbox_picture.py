#!/usr/bin/env python3
"""dosbox_picture.py -- the same picture painted in DosAT and in DOSBox-X, compared.

dosbox_compare.py asks for video memory and registers; this looks at what reaches the
screen. One guest program (assembled here with nasm from SCENES) sets a mode, fills its
memory with coloured cells, moves the registers a game moves -- start address, split,
panning, pitch, row height, palettes, the unchained modes programmed by hand -- and
stands still. DOSBox-X's window is read from the frames SDL's dummy driver writes to
files; DosAT's from the panel (console_play._grab), under gwemu.

    python3 scripts/dosbox_picture.py --dosbox DIR/usr/bin/dosbox-x --core dosat.bin \\
        --elf dos_core.elf --out sheet.png [--only split,320x400] [--save DIR | --ref DIR]

The panel is 320x240 and DOSBox-X draws the mode's own size, so the two are laid over
each other: the columns by the ratio of the widths, the rows by the one of FITS that
agrees best (it is printed: a mode that only matches when cropped is a finding too).
Points in the middle of the cells are compared, not the edges, which any scaling moves.
The sheet has DOSBox-X's picture, DosAT's, and the points that differ, a row a scene.
LOOK at it: a low score is a question, not a fault. Nothing here measures speed.
"""
import argparse
import atexit
import glob
import os
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [ROOT, os.path.join(ROOT, "scripts")]

ASM = """org 100h
cpu 386
%macro crtc 2
 mov dx,3D4h
 mov ax,%1 | (%2) << 8
 out dx,ax
%endmacro
%macro seqr 2
 mov dx,3C4h
 mov ax,%1 | (%2) << 8
 out dx,ax
%endmacro
%macro gcr 2
 mov dx,3CEh
 mov ax,%1 | (%2) << 8
 out dx,ax
%endmacro
%macro attr 2
 mov dx,3DAh
 in al,dx
 mov dx,3C0h
 mov al,%1
 out dx,al
 mov al,%2
 out dx,al
 mov al,20h
 out dx,al
%endmacro
%macro misc 1
 seqr 0,1
 mov dx,3C2h
 mov al,%1
 out dx,al
 seqr 0,3
%endmacro
%macro mode 1
 mov ax,%1
 int 10h
%endmacro
; fill SEGMENT, bytes in a row, rows, shift of the column, what becomes of the colour
%macro fill 5
 mov ax,%1
 mov es,ax
 xor di,di
 xor dx,dx
%%y: xor cx,cx
%%x: mov ax,cx
 shr ax,%4
 lea eax,[eax+eax*2]
 mov bp,dx
 shr bp,4
 imul bp,bp,7
 add ax,bp
 inc ax
 %5
 stosb
 inc cx
 cmp cx,%2
 jb %%x
 inc dx
 cmp dx,%3
 jb %%y
%endmacro
%macro dac 4
 mov dx,3C8h
 mov al,%1
 out dx,al
 inc dx
 mov al,%2
 out dx,al
 mov al,%3
 out dx,al
 mov al,%4
 out dx,al
%endmacro
%define C256 call c256
%define C16 call c16
; 256 colours, every plane at once, then a thin line that only plane 1 has
%macro unchained 2
 seqr 2,0Fh
 fill 0A000h,%1,%2,2,C256
 seqr 2,2
 mov di,1
 mov cx,%1*%2/4
 mov al,15
%%l: stosb
 add di,3
 loop %%l
 seqr 2,0Fh
%endmacro
; 16 colours, by write mode 2
%macro planar 2
 seqr 2,0Fh
 gcr 5,2
 gcr 8,0FFh
 fill 0A000h,%1,%2,1,C16
 gcr 5,0
%endmacro
%macro unlock 0
 mov dx,3D4h
 mov al,11h
 out dx,al
 inc dx
 in al,dx
 and al,7Fh
 out dx,al
%endmacro
%macro modex 0
 mode 13h
 seqr 4,6
 misc 0E3h
 unlock
 crtc 6,0Dh
 crtc 7,3Eh
 crtc 9,41h
 crtc 10h,0EAh
 crtc 11h,0ACh
 crtc 12h,0DFh
 crtc 14h,0
 crtc 15h,0E7h
 crtc 16h,6
 crtc 17h,0E3h
%endmacro
%macro mode360 1
 mode 13h
 seqr 4,6
 misc 0E7h
 unlock
 crtc 0,6Bh
 crtc 1,59h
 crtc 2,5Ah
 crtc 3,8Eh
 crtc 4,5Eh
 crtc 5,8Ah
 crtc 6,0Dh
 crtc 7,3Eh
 crtc 9,%1
 crtc 10h,0EAh
 crtc 11h,0ACh
 crtc 12h,0DFh
 crtc 13h,2Dh
 crtc 14h,0
 crtc 15h,0E7h
 crtc 16h,6
 crtc 17h,0E3h
%endmacro
%macro cga 0
 mov ax,0B800h
 mov es,ax
 xor di,di
%%l: mov ax,di
 and ax,1FFFh
 xor dx,dx
 mov bx,80
 div bx
 shr ax,3
 imul ax,ax,7
 shr dx,2
 add ax,dx
 add ax,dx
 add ax,dx
 inc ax
 and ax,3
 imul ax,ax,55h
 stosb
 cmp di,4000h
 jb %%l
%endmacro
; text: a full block and the colour, or a space and the ground behind it
%macro text 3
 mov ax,0B800h
 mov es,ax
 xor di,di
%%l: mov ax,di
 shr ax,1
 xor dx,dx
 mov bx,%1
 div bx
 shr ax,1
 imul ax,ax,7
 shr dx,1
 add ax,dx
 add ax,dx
 add ax,dx
 inc ax
 %3
 mov ah,al
 mov al,%2
 stosw
 cmp di,%1*50*2
 jb %%l
%endmacro
 cld
 mov byte [4],0
 xor ax,ax
 mov fs,ax
 mov byte [fs:4F0h],0
 mov si,81h
.sp: lodsb
 cmp al,' '
 je .sp
 cmp al,'0'
 jb all
 sub al,'0'
 mov bl,al
 lodsb
 sub al,'0'
 xchg al,bl
 mov ah,10
 mul ah
 add al,bl
 cbw
 mov bx,ax
 add bx,bx
 call [scenes+bx]
stay: hlt
 jmp stay
all: mov word [now],0
.n: mov bx,[now]
 cmp bx,COUNT
 jae .end
 add bx,bx
 call [scenes+bx]
 mov al,[now]
 inc al
 mov [fs:4F0h],al
 mov cx,WAIT
.t: mov ax,[fs:46Ch]
.u: hlt
 cmp ax,[fs:46Ch]
 je .u
 loop .t
 inc word [now]
 jmp .n
.end: mov byte [fs:4F0h],0FFh
 jmp stay
c256: and al,7Fh
 add al,32
 ret
c16: and al,15
 ret
c64: and al,63
 ret
ground: shl al,4
 and al,70h
 ret
now: dw 0
"""

M13 = "mode 13h\n fill 0A000h,320,204,4,C256\n"
SCENES = [
    ("13h", M13),
    ("13h start 40 rows down", M13 + "crtc 0Ch,0Ch\n crtc 0Dh,80h"),
    ("13h start 32 columns right", M13 + "crtc 0Dh,8"),
    ("13h split at row 150", M13 + "crtc 0Ch,0Ch\n crtc 0Dh,80h\n unlock\n crtc 18h,2Bh\n crtc 7,1Fh\n crtc 9,1"),
    ("13h panned 2 pixels", M13 + "attr 33h,4"),
    ("13h every row four lines", M13 + "crtc 9,43h"),
    ("13h palette by DAC mask", M13 + "mov dx,3C6h\n mov al,0F7h\n out dx,al"),
    ("13h screen off", M13 + "seqr 1,21h"),
    ("13h unchained", "mode 13h\n seqr 4,6\n crtc 14h,0\n crtc 17h,0E3h\n unchained 80,400"),
    ("13h after 0Dh", "mode 0Dh\n" + M13),
    ("13h after 0Dh, its palette kept", "mov ax,1201h\n mov bl,31h\n int 10h\n mode 0Dh\n mov ax,1200h\n"
     " mov bl,31h\n int 10h\n mode 0Dh\n mov ax,1201h\n mov bl,31h\n int 10h\n" + M13.replace("C256", "{call c64}")
     + "mov ax,1200h\n mov bl,31h\n int 10h"),
    ("320x400", "mode 13h\n seqr 4,6\n crtc 14h,0\n crtc 17h,0E3h\n crtc 9,40h\n unchained 80,400"),
    ("320x240", "modex\n unchained 80,480"),
    ("320x240 pitch 384, moved", "modex\n crtc 13h,30h\n unchained 96,480\n crtc 0Ch,7\n crtc 0Dh,8Ch"),
    ("320x240 split at row 200", "modex\n unchained 80,480\n crtc 0Ch,0Ch\n crtc 0Dh,80h\n crtc 18h,8Fh\n crtc 7,3Eh\n crtc 9,1"),
    ("320x480", "modex\n crtc 9,40h\n unchained 80,480"),
    ("360x240", "mode360 41h\n unchained 90,480"),
    ("360x480", "mode360 40h\n unchained 90,480"),
    ("0Dh", "mode 0Dh\n planar 40,400"),
    ("0Dh start 50 rows down", "mode 0Dh\n planar 40,400\n crtc 0Ch,7\n crtc 0Dh,0D0h"),
    ("0Dh pitch 48, panned 4", "mode 0Dh\n crtc 13h,18h\n planar 48,400\n attr 13h,4"),
    ("0Dh split at row 150", "mode 0Dh\n planar 40,400\n crtc 0Ch,7\n crtc 0Dh,0D0h\n unlock\n crtc 18h,2Bh\n crtc 7,1Fh\n crtc 9,80h"),
    ("0Dh palette moved", "mode 0Dh\n planar 40,200\n mov ax,1000h\n mov bx,3F02h\n int 10h\n mov ax,1000h\n mov bx,1405h\n int 10h"),
    ("0Dh colour select", "mode 0Dh\n planar 40,200\n attr 14h,1"),
    ("0Dh plane 3 off", "mode 0Dh\n planar 40,200\n attr 12h,7"),
    ("0Eh", "mode 0Eh\n planar 80,200"),
    ("0Eh start 60 rows down", "mode 0Eh\n planar 80,400\n crtc 0Ch,12h\n crtc 0Dh,0C0h"),
    ("10h", "mode 10h\n planar 80,350"),
    ("0Eh split at row 150", "mode 0Eh\n planar 80,400\n crtc 0Ch,12h\n crtc 0Dh,0C0h\n unlock\n crtc 18h,2Bh\n crtc 7,1Fh\n crtc 9,80h"),
    ("10h split at row 250", "mode 10h\n planar 80,350\n crtc 0Ch,6\n crtc 0Dh,40h\n unlock\n crtc 18h,0F9h\n crtc 7,0Fh\n crtc 9,0"),
    ("12h", "mode 12h\n planar 80,480"),
    # The Incredible Machine's: 368 rows of a page, 80 of score board from offset 0, 448 shown.
    ("12h split at row 368", "mode 12h\n planar 80,560\n crtc 0Ch,19h\n unlock\n crtc 18h,6Fh\n crtc 7,3Eh\n crtc 9,0\n crtc 15h,0BFh"),
    # The DAC entries a VGA BIOS puts behind colours 6 and 8-15 (Borland's SetRGBPalette writes them).
    ("0Dh DAC entries", "mode 0Dh\n planar 40,200\n dac 16,10,40,63\n dac 20,63,40,0\n dac 23,0,63,30\n "),
    ("10h DAC entries", "mode 10h\n planar 80,350\n dac 20,63,0,20\n dac 56,10,40,63\n dac 60,63,40,0\n dac 63,0,63,30\n "),
    ("12h DAC entries", "mode 12h\n planar 80,480\n dac 20,63,0,20\n dac 56,10,40,63\n dac 60,63,40,0\n dac 63,0,63,30\n "),
    ("03h DAC entries", "mode 3\n text 80,0DBh,{and al,15}\n dac 20,63,0,20\n dac 56,10,40,63\n dac 60,63,40,0\n dac 63,0,63,30\n "),
    ("04h DAC entries", "mode 4\n cga\n dac 19,63,0,20\n dac 21,10,40,63\n dac 23,63,40,0"),
    ("04h attribute palette", "mode 4\n cga\n attr 1,2\n attr 2,14h"),
    ("04h", "mode 4\n cga"),
    ("04h palette 0, blue ground", "mode 4\n cga\n mov ah,0Bh\n mov bx,1\n int 10h\n mov ah,0Bh\n mov bx,100h\n int 10h"),
    ("05h", "mode 5\n cga"),
    ("06h", "mode 6\n cga"),
    ("01h", "mode 1\n text 40,0DBh,{and al,15}"),
    ("03h", "mode 3\n text 80,0DBh,{and al,15}"),
    ("03h grounds", "mode 3\n text 80,20h,{call ground}"),
    ("03h bright grounds", "mode 3\n mov ax,1003h\n mov bl,0\n int 10h\n text 80,20h,{shl al,4}"),
    ("03h start 10 rows down", "mode 3\n text 80,0DBh,{and al,15}\n crtc 0Ch,3\n crtc 0Dh,20h"),
    ("03h 50 rows", "mode 3\n mov ax,1112h\n mov bl,0\n int 10h\n text 80,0DBh,{and al,15}"),
    ("160x100 of text", "mode 3\n crtc 9,3\n text 80,0DEh,{ror al,4}"),
]
FITS = ((200, 20), (240, 0), (225, 7), (200, 0), (200, 40), (210, 15), (175, 32))   # rows of the panel, the first one


def build(d):
    src = ASM.replace("COUNT", str(len(SCENES))).replace("WAIT", "36").replace(" mov byte [4],0\n", "")
    for i, (_, a) in enumerate(SCENES):
        src += f"s{i}:\n {a}\n ret\n"
    src += "scenes: dw " + ",".join(f"s{i}" for i in range(len(SCENES))) + "\n"
    p = os.path.join(d, "pic.asm")
    with open(p, "w") as f:
        f.write(src)
    subprocess.run(["nasm", "-f", "bin", "-w-all", "-o", os.path.join(d, "PIC.COM"), p], check=True)
    return os.path.join(d, "PIC.COM")


def in_dosbox(exe, tmp, com, i):
    from PIL import Image
    d = os.path.join(tmp, f"dbx{i}")
    os.makedirs(d + "/c")
    shutil.copy(com, d + "/c")
    with open(d + "/c.conf", "w") as f:
        f.write("[sdl]\noutput=surface\n[dosbox]\nmachine=svga_s3\nmemsize=8\nstartbanner=false\nquit warning=false\n"
                "[render]\nscaler=none\naspect=false\ndoublescan=false\n[cpu]\ncycles=fixed 60000\n[log]\nlogfile=/dev/null\n"
                f"[autoexec]\nmount c {d}/c\nc:\nPIC.COM {i:02d}\n")
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", SDL_VIDEO_DUMMY_SAVE_FRAMES="1")
    top = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(exe))))
    for r, _, _ in os.walk(top):
        if r.endswith("x86_64-linux-gnu"):
            env["LD_LIBRARY_PATH"] = r
            break
    p = subprocess.Popen([exe, "-conf", "c.conf", "-nogui", "-nomenu"], cwd=d, env=env, stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(7)
    finally:
        p.kill()
        p.wait()
    n = sorted(glob.glob(d + "/*.bmp"))
    im = None
    for f in reversed(n[-3:]):                   # the last one may be half written
        try:
            im = Image.open(f).convert("RGB")
            im.load()
            break
        except OSError:
            im = None
    shutil.rmtree(d, ignore_errors=True)
    return im


def in_dosat(args, tmp, com):
    from console_play import _grab
    from scripts.common import tier2_media
    from scripts.common.elf import get_symbols
    from scripts.common.probe import guest_read
    from scripts.common.target import Image, open_target
    fw = tier2_media.firmware_dir(args.firmware_dir)
    content = os.path.join(tmp, "content")
    shutil.copytree(os.path.join(os.path.dirname(os.path.abspath(fw)), "sd_content"), content)
    os.makedirs(content + "/dos/PIC", exist_ok=True)
    shutil.copy(com, content + "/dos/PIC")
    rom = os.path.join(tmp, "PIC.dos")
    with open(rom, "w") as f:
        f.write(args.cfg.replace("\\n", "\n") + "[autoexec]\nPIC.COM\n")
    sd = os.path.join(tmp, "sd.img")
    subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd, "--core", args.core, "--rom", rom,
                    "--content", content], check=True, stdout=subprocess.DEVNULL, cwd=ROOT)
    S = get_symbols(args.elf)
    run = open_target(args, Image(bank1=os.path.join(fw, "qemu_bank1.bin"), bank2=os.path.join(fw, "qemu_bank2.bin"),
                                  extflash=os.path.join(fw, "extflash.bin"), sdcard=sd, elf=args.elf, intflash_bank=1))
    got, seen, since, end = {}, 0, 0, time.time() + 240
    try:
        run.start()
        b = run.backend
        while time.time() < end and seen != 255:
            time.sleep(0.15)
            try:
                if b.read_uint32(S["core_magic"]) != 0x54494E59 or not b.read_uint32(S["core_ready"]):
                    continue
                k = guest_read(b, S, 0x4F0, 1)[0]
                if k > len(SCENES) and not got:     # before the program: whatever memory had
                    continue
                if k != seen:
                    seen, since = k, time.time()
                elif 0 < k <= len(SCENES) and k - 1 not in got and time.time() - since > 0.7:
                    got[k - 1] = _grab(b, S)[0]
                    print(f"  {k}", end="", flush=True)
                if b.read_uint32(S["guest_halted"]):
                    print(f"\n  DosAT stopped in scene {seen + 1}")
                    break
            except Exception as e:                 # the timeline's end stops the emulator
                print("\n ", type(e).__name__, e)
                break
        print()
    finally:
        run.stop()
    return got


def judge(x, a):
    """The best agreement over FITS -> (share of the points, the fit, the points that differ)."""
    best = (-1, None, [])
    w, h = x.size
    for rows, top in FITS:
        bad = n = 0
        off = []
        for cy in range(4, h, 16 if h > 240 else 8):
            for cx in range(w // 80, w, w // 40):
                p = x.getpixel((cx, cy))
                q = a.getpixel((min(319, cx * 320 // w), min(239, top + cy * rows // h)))
                n += 1
                if max(abs(i - j) for i, j in zip(p, q)) > 24:
                    bad += 1
                    off.append((min(319, cx * 320 // w), min(239, top + cy * rows // h)))
        if 1 - bad / n > best[0]:
            best = (1 - bad / n, (rows, top), off)
    return best


def main():
    from PIL import Image, ImageDraw
    from scripts.common.target import add_target_args
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("--dosbox", help="the dosbox-x program")
    p.add_argument("--core", default="dosat.bin")
    p.add_argument("--elf", default="build/core/dos_core.elf")
    p.add_argument("--only", default="", help="scenes with one of these texts, by commas")
    p.add_argument("--save", help="keep DOSBox-X's pictures in this folder")
    p.add_argument("--ref", help="pictures kept by --save, in place of DOSBox-X")
    p.add_argument("--out", default="build/run/picture.png", help="the sheet")
    p.add_argument("--cfg", default="", help=r"lines for the .dos, e.g. '[video]\nvga_pages = 3\n'")
    p.add_argument("--dosbox-only", action="store_true")
    p.add_argument("--jobs", type=int, default=3, help="DOSBox-X programs at once")
    p.add_argument("--firmware-dir", default="references/game-and-watch-retro-go-sd/build")
    args = p.parse_args()
    if args.only:
        SCENES[:] = [s for s in SCENES if any(t in s[0] for t in args.only.split(","))]
    os.makedirs(os.path.join(ROOT, "build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="picture-", dir=os.path.join(ROOT, "build", "run"))
    atexit.register(lambda: args.keep_temp or shutil.rmtree(tmp, ignore_errors=True))
    if args.timeline is None:
        args.timeline = os.path.join(tmp, "open.tl")
        with open(args.timeline, "w") as f:
            f.write(f"4.0 press a\n5.0 press a\n{20 + 3 * len(SCENES)}.0 quit\n")
    com = build(tmp)
    file = lambda d, n: os.path.join(d, "".join(c if c.isalnum() else "_" for c in n) + ".png")
    if args.ref:
        dbx = [Image.open(file(args.ref, n)).convert("RGB") for n, _ in SCENES]
    else:
        with ThreadPoolExecutor(args.jobs) as ex:
            dbx = list(ex.map(lambda i: in_dosbox(args.dosbox, tmp, com, i), range(len(SCENES))))
        if args.save:
            os.makedirs(args.save, exist_ok=True)
            for (n, _), im in zip(SCENES, dbx):
                if im:
                    im.save(file(args.save, n))
    at = {} if args.dosbox_only else in_dosat(args, tmp, com)
    sheet = Image.new("RGB", (3 * 164, 136 * len(SCENES)), (40, 40, 40))
    d = ImageDraw.Draw(sheet)
    low = 0
    for i, (n, _) in enumerate(SCENES):
        x, a, y = dbx[i], at.get(i), i * 136
        t = f"{n}: "
        if x:
            sheet.paste(x.resize((160, 120)), (0, y + 14))
            t += f"{x.size[0]}x{x.size[1]} "
        if a:
            sheet.paste(a.resize((160, 120)), (164, y + 14))
        if x and a:
            s, fit, off = judge(x, a)
            low += s < 0.97
            t += f"{100 * s:.0f}% rows {fit[0]} from {fit[1]}"
            for px, py in off:
                d.rectangle((328 + px // 2 - 1, y + 14 + py // 2 - 1, 328 + px // 2 + 1, y + 14 + py // 2 + 1), fill=(255, 60, 60))
        else:
            low += not args.dosbox_only
            t += "no picture"
        d.text((2, y + 1), t, fill=(255, 255, 255))
        print(("  " if "100%" in t else "* ") + t, flush=True)
    sheet.save(args.out)
    return low


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
