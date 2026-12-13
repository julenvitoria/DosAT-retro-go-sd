#!/usr/bin/env python3
"""
Turn guest .dsk images into the FOLDER layout (X86_FOLDER=1 core,
x86_hostfs.c): the image's files go to <out>/dos/<NAME>/ and a launcher
<out>/roms/dos/<NAME>.dos is written beside them, so <out> mirrors the card's
root and can be copied onto it as it is.

    python3 scripts/dsk2dir.py OUT A.dsk [B.dsk ...] [--cfg-dir DIR]

The launcher IS the title's .cfg: the folder core reads its settings from
/roms/dos/<NAME>.dos and from nowhere else (/data/dos/dosat/ is the .dsk
core's). With --cfg-dir holding <NAME>.cfg that text is written into the
.dos; otherwise the .dos is one comment line, a title with no settings.

--console pushes each converted title onto the REAL console's card over the
probe (launcher, then the files). The probe's helper cannot create a
directory, so /dos/<NAME>/ must already exist: launch the title's .dos once
with the folder core (dosatc.bin), which creates it. A title with
subdirectories gets an AUTOEXEC.BAT of MD lines first (the core carries MD
out); launch it once more and run --console again to push the files.

A partitioned image (a hard disk, C:) is read from its first partition; a
floppy image from sector 0. Needs mtools (mcopy). Names are kept as they are
in the image: they are already 8.3, which is what the folder mount needs on
an exFAT card, where long names have no 8.3 alias.
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys


def fat_offset(path):
    """Byte offset of the FAT volume in the image: 0 for a floppy, the first
    partition's start for a partitioned disk."""
    with open(path, "rb") as f:
        mbr = f.read(512)
    if len(mbr) < 512 or mbr[510:512] != b"\x55\xaa":
        return 0
    looks_fat = mbr[0] in (0xEB, 0xE9) and (b"FAT" in mbr[0x36:0x3E] or
                                            b"FAT" in mbr[0x52:0x5A])
    if looks_fat:
        return 0
    for i in range(4):
        e = mbr[0x1BE + 16 * i: 0x1CE + 16 * i]
        if e[4] != 0:
            return struct.unpack("<I", e[8:12])[0] * 512
    return 0


def convert(dsk, out, cfg_dir=None):
    if not os.path.exists(dsk):
        print(f"{dsk}: not found, skipped")
        return
    name = os.path.splitext(os.path.basename(dsk))[0]
    dst = os.path.join(out, "dos", name)
    if os.path.exists(dst):
        shutil.rmtree(dst)
    os.makedirs(dst)
    spec = f"{dsk}@@{fat_offset(dsk)}"
    r = subprocess.run(["mcopy", "-s", "-n", "-m", "-i", spec, "::*", dst + "/"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"{dsk}: mcopy failed: {r.stderr.strip()}")
    launcher_dir = os.path.join(out, "roms", "dos")
    os.makedirs(launcher_dir, exist_ok=True)
    text = b"# DosAT: C: is /dos/" + name.encode() + b"/\r\n"
    if cfg_dir:
        cfg = os.path.join(cfg_dir, name + ".cfg")
        if os.path.exists(cfg):
            with open(cfg, "rb") as f:
                text = f.read()
    with open(os.path.join(launcher_dir, name + ".dos"), "wb") as f:
        f.write(text)
    files = sum(len(fs) for _, _, fs in os.walk(dst))
    size = sum(os.path.getsize(os.path.join(d, x))
               for d, _, fs in os.walk(dst) for x in fs)
    print(f"{name}: {files} files, {size // 1024} KB -> {dst}")
    return name


def remote_dirs_exist(g, name, dirs):
    for d in dirs:
        parent, leaf = os.path.split(d)
        rp = f"/dos/{name}" + (f"/{parent.replace(os.sep, '/')}" if parent else "")
        try:
            listing = g.sd_list_dir(rp).splitlines()
        except Exception:
            return False
        if leaf + "/" not in listing:
            return False
    return True


def push_console(out, names):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from console_play import sd
    b, g = sd()
    try:
        try:
            present = g.sd_list_dir("/dos").splitlines()
        except Exception:
            present = []
        for name in names:
            src = os.path.join(out, "dos", name)
            launcher = os.path.join(out, "roms", "dos", name + ".dos")
            with open(launcher, "rb") as f:
                g.sd_write_file(f"/roms/dos/{name}.dos", f.read())
            if name + "/" not in present:
                print(f"{name}: /dos/{name}/ does not exist yet: launch {name}.dos once")
                continue
            dirs = sorted(os.path.relpath(d, src) for d, _, _ in os.walk(src)
                          if d != src)
            if dirs and not remote_dirs_exist(g, name, dirs):
                # The core carries out MD in AUTOEXEC.BAT (src/main.c,
                # parse_batch): one launch of this makes the directories.
                bat = "".join(f"MD {d.replace(os.sep, chr(92))}\r\n" for d in dirs)
                try:
                    g.sd_write_file(f"/dos/{name}/AUTOEXEC.BAT", bat.encode())
                except Exception:
                    print(f"{name}: /dos/{name}/ does not exist: launch {name}.dos once")
                    continue
                print(f"{name}: needs {len(dirs)} directories: launch {name}.dos "
                      f"once more, then run this again")
                continue
            for d, _, fs in os.walk(src):
                rel = os.path.relpath(d, src).replace(os.sep, "/")
                rdir = f"/dos/{name}" + ("" if rel == "." else "/" + rel)
                for x in sorted(fs):
                    with open(os.path.join(d, x), "rb") as f:
                        data = f.read()
                    print(f"  {rdir}/{x} ({len(data) // 1024} KB)", flush=True)
                    g.sd_write_file(f"{rdir}/{x}", data)
            print(f"{name}: pushed")
    finally:
        b.reset_and_halt()
        b.resume()
        b.close()


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", help="card-root-shaped output folder")
    p.add_argument("dsk", nargs="+")
    p.add_argument("--cfg-dir", help="where <NAME>.cfg files are, for the launchers")
    p.add_argument("--console", action="store_true",
                   help="also push the titles to the console's card (see above)")
    a = p.parse_args()
    names = [convert(d, a.out, a.cfg_dir) for d in a.dsk]
    if a.console:
        push_console(a.out, [n for n in names if n])


if __name__ == "__main__":
    main()
