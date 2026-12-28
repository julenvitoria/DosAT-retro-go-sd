"""ELF symbol helpers, shared by every tier and both targets."""

import struct
import subprocess


def get_symbols(elf_file):
    """{name: address} for an ELF. Works for our core, the bare-metal harness,
    and the retro-go firmware alike."""
    res = subprocess.run(["arm-none-eabi-nm", elf_file],
                         capture_output=True, text=True)
    syms = {}
    for line in res.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            try:
                syms[parts[2]] = int(parts[0], 16)
            except ValueError:
                pass
    return syms


def nearest_symbol(syms, addr):
    """'name+0xoff' for an address, for readable fault and PC reports."""
    best = None
    for name, a in syms.items():
        if a <= addr and (best is None or a > best[1]):
            best = (name, a)
    return f"{best[0]}+0x{addr - best[1]:x}" if best else "?"


def code_damage(backend, elf_file, hi=0x10000):
    """Addresses below `hi` (ITCM) where the target's code is not the ELF's.

    The interpreter lives at address 0, so a store through a NULL page pointer
    lands on it and nothing faults: Hexen's loading screen drew its text there
    and died one launch in nine (2026-12-28). Nothing writes ITCM code after it
    is loaded, so any difference at all is somebody's stray store.
    """
    with open(elf_file, "rb") as f:
        elf = f.read()
    shoff, = struct.unpack_from("<I", elf, 32)
    size, count = struct.unpack_from("<HH", elf, 46)
    bad = []
    for i in range(count):
        _, kind, flags, addr, off, n = struct.unpack_from(
            "<6I", elf, shoff + i * size)
        if kind != 1 or flags & 6 != 6 or addr >= hi:   # PROGBITS, ALLOC|EXEC
            continue
        n = min(n, hi - addr)
        for o in range(0, n, 16384):
            k = min(16384, n - o)
            got = bytes(backend.read_memory(addr + o, k))
            want = elf[off + o:off + o + k]
            if got != want:
                bad += [addr + o + j for j in range(k) if got[j] != want[j]]
    return bad
