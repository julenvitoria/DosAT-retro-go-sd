"""Build small ISO 9660 images (and their raw 2,352-byte .bin form) in memory.

Used by tests/test_cd.py to give the core's CD drive (x86_cd.c) an image whose
every byte the test knows. No external tool: genisoimage/xorriso are not on
every machine, and the subset the core reads -- the Primary Volume Descriptor,
directory extents, file extents -- is small enough to write out exactly.

    files = {"README.TXT": b"...", "DATA/LEVEL1.DAT": b"..."}
    iso = build_iso(files, volume_id="TESTCD")
    raw = to_raw(iso, mode=1)      # what a .bin of a MODE1/2352 track holds

Names are ISO level 1 (8.3, upper case) and are written with the ";1"
version suffix, as mastering tools write them; directories may nest. Each
directory must fit in one 2,048-byte sector, which a test never comes close to.
"""

import struct

SECTOR = 2048


def _both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def _both32(v):
    return struct.pack("<I", v) + struct.pack(">I", v)


def _date7(y=1995, mo=6, d=15, h=12, mi=30, s=20):
    return bytes([y - 1900, mo, d, h, mi, s, 0])


def _dirrec(name, lba, size, is_dir, date=None):
    nb = name if isinstance(name, bytes) else name.encode("ascii")
    ln = 33 + len(nb)
    ln += ln & 1
    r = bytes([ln, 0]) + _both32(lba) + _both32(size) + (date or _date7())
    r += bytes([2 if is_dir else 0, 0, 0]) + _both16(1) + bytes([len(nb)]) + nb
    return r + b"\0" * (ln - len(r))


def build_iso(files, volume_id="CDROM", copyright_file="COPYRIGH.TXT"):
    """`files` maps "DIR/SUB/NAME.EXT" to bytes. Returns the image bytes."""
    # The directory tree: path tuple -> {"dirs": set, "files": [names]}
    tree = {(): {"dirs": [], "files": []}}
    for path in files:
        parts = tuple(path.upper().split("/"))
        for i in range(1, len(parts)):
            d = parts[:i]
            if d not in tree:
                tree[d] = {"dirs": [], "files": []}
                tree[parts[:i - 1]]["dirs"].append(parts[i - 1])
        tree[parts[:-1]]["files"].append(parts[-1])

    dirs = sorted(tree, key=lambda t: (len(t), t))      # breadth first
    lba = 20                                            # 16 PVD, 17 end, 18/19 path tables
    dir_lba = {}
    for d in dirs:
        dir_lba[d] = lba
        lba += 1
    file_lba = {}
    for path, data in files.items():
        key = tuple(path.upper().split("/"))
        file_lba[key] = (lba, len(data))
        lba += max(1, (len(data) + SECTOR - 1) // SECTOR)
    total = lba

    img = bytearray(total * SECTOR)

    def put(sector, data):
        img[sector * SECTOR:sector * SECTOR + len(data)] = data

    for d in dirs:
        parent = d[:-1] if d else ()
        body = _dirrec(b"\0", dir_lba[d], SECTOR, True)
        body += _dirrec(b"\1", dir_lba[parent], SECTOR, True)
        for name in sorted(tree[d]["dirs"]):
            body += _dirrec(name, dir_lba[d + (name,)], SECTOR, True)
        for name in sorted(tree[d]["files"]):
            flba, size = file_lba[d + (name,)]
            nm = name if "." in name else name + "."
            body += _dirrec(nm + ";1", flba, size, False)
        assert len(body) <= SECTOR, "directory %r does not fit one sector" % (d,)
        put(dir_lba[d], body)

    for path, data in files.items():
        put(file_lba[tuple(path.upper().split("/"))][0], data)

    # Path tables (L and M): one entry per directory, parents first.
    num = {d: i + 1 for i, d in enumerate(dirs)}
    lpt, mpt = b"", b""
    for d in dirs:
        name = d[-1].encode() if d else b"\0"
        par = num[d[:-1]] if d else 1
        pad = b"\0" if len(name) & 1 else b""
        lpt += bytes([len(name), 0]) + struct.pack("<IH", dir_lba[d], par) + name + pad
        mpt += bytes([len(name), 0]) + struct.pack(">IH", dir_lba[d], par) + name + pad
    put(18, lpt)
    put(19, mpt)

    pvd = bytearray(SECTOR)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[8:40] = b"DOSAT".ljust(32)
    pvd[40:72] = volume_id.encode().ljust(32)
    pvd[80:88] = _both32(total)
    pvd[120:124] = _both16(1)
    pvd[124:128] = _both16(1)
    pvd[128:132] = _both16(SECTOR)
    pvd[132:140] = _both32(len(lpt))
    pvd[140:144] = struct.pack("<I", 18)
    pvd[148:152] = struct.pack(">I", 19)
    pvd[156:190] = _dirrec(b"\0", dir_lba[()], SECTOR, True)
    for off in (190, 318, 446, 574):
        pvd[off:off + 128] = b" " * 128
    pvd[702:739] = copyright_file.encode().ljust(37)
    pvd[739:776] = b" " * 37
    pvd[776:813] = b" " * 37
    for off in (813, 830, 847, 864):
        pvd[off:off + 17] = b"1995061512302000\0"
    pvd[881] = 1
    put(16, pvd)

    term = bytearray(SECTOR)
    term[0] = 255
    term[1:6] = b"CD001"
    term[6] = 1
    put(17, term)
    return bytes(img)


def to_raw(iso, mode=1):
    """The image as raw 2,352-byte sectors: sync, header, data (MODE1), or
    sync, header, 8-byte subheader, data (MODE2 form 1). EDC/ECC are zeros --
    nothing the core reads checks them."""
    out = bytearray()
    sync = b"\0" + b"\xff" * 10 + b"\0"
    for i in range(len(iso) // SECTOR):
        a = i + 150
        hdr = bytes([_bcd(a // 4500), _bcd((a // 75) % 60), _bcd(a % 75), mode])
        data = iso[i * SECTOR:(i + 1) * SECTOR]
        if mode == 1:
            sec = sync + hdr + data + b"\0" * 288
        else:
            sec = sync + hdr + b"\0" * 8 + data + b"\0" * 280
        assert len(sec) == 2352
        out += sec
    return bytes(out)


def _bcd(v):
    return ((v // 10) << 4) | (v % 10)
