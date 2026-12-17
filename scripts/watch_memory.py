#!/usr/bin/env python3
"""
Stop the target on a write to a given address, and name what wrote it.

`probe.py` samples; this catches. When guest memory is being corrupted, polling
never sees the write that did it -- it is one instruction among millions -- so
this sets a real data watchpoint and reports the ARM PC at the stop, resolved
against the ELF. Inside our interpreter that PC is the handler, which names the
guest instruction class immediately.

Addresses may be a raw 0x..., a symbol, a POINTER dereference with an offset,
or `guest:0xLIN` for a guest LINEAR address. Guest memory needs the last form:
`guest_ram` is a frame POOL since demand paging landed, so `*guest_ram+OFF`
reads an unrelated resident page. That spelling is REFUSED rather than served.

    # who is scribbling on the relocated stub at guest linear 0x2E920?
    python3 scripts/watch_memory.py --retrogo --wait-magic \\
        --addr guest:0x2E920 --length 4

    # a plain global, and keep going for the first three writes
    python3 scripts/watch_memory.py --retrogo --wait-magic \\
        --addr core_ready --hits 3

Each hit also reports the guest's own EIP/CS, so a corrupting write can be tied
back to the guest instruction that issued it, not just to our handler.

ON SILICON the backend is OpenOCD's TCL port, which has no GDB stop replies:
the watchpoint is `wp` (a DWT comparator: power-of-two length, aligned -- see
--align), --break is `bp ... hw`, and a stop is found by polling `curstate`.
The timeline is played over the same connection, because the probe allows only
one. --rounds/--halt-ms halt the target periodically while waiting, which is
what a probe sample does: the PINBALLD halt needed those halts to show up.

    # who ends a DOS process, on the console, while the ball is played
    python3 scripts/watch_memory.py --retrogo --target hardware --no-flash \
        --elf build/core/dos_core.elf --timeline ../vid4/ball.tl \
        --addr dos_exec_depth --hits 4 --timeout 8 --rounds 12 --halt-ms 400
"""

import argparse
import os
import sys
import time

sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from scripts.common.probe import (                       # noqa: E402
    describe_pc, load_symbol_maps, reject_guest_ram, wait_for_value,
)
from scripts.common.target import Image, add_target_args, open_target  # noqa: E402
from scripts.common.watchpoint import (                  # noqa: E402
    clear_code_breakpoint, clear_write_watchpoint, set_code_breakpoint,
    set_write_watchpoint, wait_for_stop,
)

FW_DIR = "references/game-and-watch-retro-go-sd/build"
CORE_MAGIC = 0x54494E59

# Byte offsets into X86CPUState, mirroring x86_offsets.inc. The index registers
# and segment bases are written back by the interpreter as it goes, so they are
# live at a watchpoint stop; cpu_state.eip is NOT -- it is only stored on exit.
# The live EIP is ARM r10 -- a HOST pointer to the next instruction byte since
# the code-pointer change, so the linear EIP is r10 - cpu->code_k
# (x86_offsets.inc CPU_CODE_K); both are read at the stop.
CPU_FIELDS = [("EAX", 0), ("EBX", 12), ("ECX", 4), ("EDX", 8), ("ESI", 24), ("EDI", 28),
              ("ES.base", 52), ("CS.base", 64), ("SS.base", 76),
              ("DS.base", 88)]
GUEST_EIP_REG = "r10"
CPU_CODE_K = 2248          # x86_offsets.inc


def resolve(backend, syms, spec):
    """'0xADDR' | 'SYM[+OFF]' | '*SYM[+OFF]' | 'guest:0xLIN'.

    `guest:` walks the fold table, which is the only correct way to reach guest
    memory since demand paging landed: `guest_ram` is a frame POOL, so
    `*guest_ram+OFF` no longer names a guest linear address at all.
    """
    if spec.startswith("guest:"):
        from scripts.common.probe import GUEST_PAGE_SIZE, FOLD_INVALID
        lin = int(spec.split(":", 1)[1], 0)
        base = backend.read_uint32(syms["guest_page_table_ptr"])
        k = backend.read_uint32(base + 4 * (lin // GUEST_PAGE_SIZE))
        if k & FOLD_INVALID:
            # Unmapped by an ageing pass is still RESIDENT: the frame keeps
            # the bytes and the next touch reinstalls the same frame.
            from scripts.common.probe import _pager_frame_host
            host = _pager_frame_host(backend, syms, lin // GUEST_PAGE_SIZE)
            if host is None:
                sys.exit(f"--addr: guest linear {lin:#x} has no frame right now")
            return host + lin % GUEST_PAGE_SIZE
        return (lin + k) & 0xFFFFFFFF
    reject_guest_ram(spec)
    deref = spec.startswith("*")
    body = spec[1:] if deref else spec
    name, _, off = body.partition("+")
    off = int(off, 0) if off else 0
    name = name.strip()
    if name.startswith("0x"):
        base = int(name, 0)
    elif name in syms:
        base = syms[name]
    else:
        sys.exit(f"--addr: symbol {name!r} not found")
    if deref:
        base = backend.read_uint32(base)
    return base + off


def main():
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("--retrogo", action="store_true",
                   help="boot retro-go + our packed core")
    p.add_argument("--firmware-dir", default=FW_DIR)
    p.add_argument("--sd", default="sdcard_retrogo.img")
    p.add_argument("--elf", default=None)
    p.add_argument("--addr", required=True,
                   metavar="0xADDR|SYM[+OFF]|*SYM[+OFF]",
                   help="address to watch; '*' dereferences the symbol first, "
                        "'guest:0xLIN' walks the fold table to guest memory")
    p.add_argument("--length", type=int, default=4,
                   help="bytes covered by the watchpoint (default 4)")
    p.add_argument("--align", action="store_true",
                   help="round the resolved address down to --length, for a "
                        "DWT window on silicon (power-of-two, aligned)")
    p.add_argument("--delay", type=float, default=0.0, metavar="SECONDS",
                   help="wait this long (after --wait-magic) before arming: "
                        "a guest page has no frame until the guest runs")
    p.add_argument("--break", dest="brk", action="store_true",
                   help="stop on EXECUTION of --addr (a hardware breakpoint, "
                        "e.g. a C function the interpreter calls on an event) "
                        "instead of on a write to it. r0 at the stop is the "
                        "function's first argument")
    p.add_argument("--rounds", type=int, default=1,
                   help="on a --timeout with no write, halt-and-resume and "
                        "keep watching, this many times in all. Each round "
                        "ends in a HALT, the same perturbation a probe sample "
                        "makes, so it reproduces faults the probe provokes")
    p.add_argument("--halt-ms", type=float, default=0.0,
                   help="hold each round's halt this long (a probe sample "
                        "keeps the CPU stopped while it reads)")
    p.add_argument("--hits", type=int, default=1,
                   help="stop this many times before giving up the watch")
    p.add_argument("--timeout", type=float, default=30.0,
                   help="seconds to wait for each hit")
    p.add_argument("--peek", action="append", default=[],
                   metavar="ADDRSPEC:N",
                   help="hexdump N bytes at ADDRSPEC on every hit; the same "
                        "address forms as --addr. Use a watchpoint on a "
                        "completion flag to get a clean snapshot of what some "
                        "load or copy actually produced. Repeatable.")
    p.add_argument("--wait-magic", action="store_true")
    args = p.parse_args()

    if args.retrogo:
        fw = args.firmware_dir
        elf = args.elf or "build/core/dos_core.elf"
        image = Image(bank1=os.path.join(fw, "qemu_bank1.bin"),
                      bank2=os.path.join(fw, "qemu_bank2.bin"),
                      extflash=os.path.join(fw, "extflash.bin"),
                      sdcard=args.sd, elf=elf, intflash_bank=1)
        if args.timeline is None:
            args.timeline = "timelines/start-preselected-game.tl"
        fw_elf = os.path.join(fw, "gw_retro_go.elf")
    else:
        elf = args.elf or "test_core.elf"
        image = Image(bank1="qemu_bank1.bin", bank2="qemu_bank2.bin",
                      extflash="extflash.bin", sdcard="sdcard.img",
                      elf=elf, intflash_bank=1)
        fw_elf = None

    syms, maps = load_symbol_maps(fw_elf, elf)
    target = open_target(args, image)
    target.start()
    try:
        backend = target.backend
        if args.wait_magic and "core_magic" in syms:
            print("waiting for core_magic...")
            if not wait_for_value(backend, syms["core_magic"], CORE_MAGIC, 30.0):
                print("core never started; watching anyway")
            else:
                print("core running")

        if args.delay:
            time.sleep(args.delay)
        backend.halt()
        addr = resolve(backend, syms, args.addr)
        if args.align:
            addr &= ~(args.length - 1)
        if args.brk:
            print(f"breaking on execution of 0x{addr:08x}")
            set_code_breakpoint(backend, addr)
        else:
            print(f"watching writes to 0x{addr:08x} ({args.length} bytes)")
            set_write_watchpoint(backend, addr, args.length)

        rounds = args.rounds
        for hit in range(1, args.hits + 1):
            reply = wait_for_stop(backend, args.timeout)
            while reply is None and rounds > 1:
                rounds -= 1
                time.sleep(args.halt_ms / 1000.0)
                reply = wait_for_stop(backend, args.timeout)
            if reply is None:
                print(f"hit {hit}: no write within {args.timeout}s")
                break
            pc = backend.read_register("pc")
            val = int.from_bytes(bytes(backend.read_memory(addr, 4)), "little")
            print(f"hit {hit}: PC=0x{pc:08x} {describe_pc(pc, maps or [syms])}"
                  f"  [addr]=0x{val:08x}")
            lr = backend.read_register("lr")
            regs = " ".join(f"r{i}=0x{backend.read_register(f'r{i}'):x}"
                            for i in (0, 1, 2, 3, 7, 12))
            print(f"        LR=0x{lr:08x} {describe_pc(lr, maps or [syms])}")
            print(f"        {regs}")
            hi = " ".join(f"r{i}=0x{backend.read_register(f'r{i}'):x}"
                          for i in (4, 5, 6, 8, 9, 11))
            sp = backend.read_register("sp")
            stk = bytes(backend.read_memory(sp, 96))
            print(f"        {hi} sp=0x{sp:08x}")
            print("        stack: " + " ".join(
                f"{int.from_bytes(stk[i:i + 4], 'little'):08x}"
                for i in range(0, 96, 4)))
            r10 = backend.read_register(GUEST_EIP_REG)
            if "cpu_state_ptr" in syms:
                cpu = backend.read_uint32(syms["cpu_state_ptr"])
                k = backend.read_uint32(cpu + CPU_CODE_K)
                print(f"        guest linear EIP=0x{(r10 - k) & 0xFFFFFFFF:05x}"
                      f" (r10=0x{r10:08x}); r0 as a code pointer: "
                      f"0x{(backend.read_register('r0') - k) & 0xFFFFFFFF:05x}")
                fields = " ".join(
                    f"{n}=0x{backend.read_uint32(cpu + o):x}"
                    for n, o in CPU_FIELDS)
                print(f"        {fields}")
                # The GUEST's stack: after an INT into our stubs it holds the
                # caller's return CS:IP and FLAGS, which name who asked.
                from scripts.common.probe import guest_read
                ss = backend.read_uint32(cpu + 76)          # SEG_SS_BASE
                esp = backend.read_uint32(cpu + 16)         # REG_ESP
                sel = [backend.read_uint32(cpu + o) & 0xFFFF
                       for o in (48, 60, 72, 84)]           # ES CS SS DS selectors
                try:
                    st = guest_read(backend, syms, (ss + (esp & 0xFFFF)) & 0xFFFFFFFF, 16)
                    words = " ".join(f"{st[i] | st[i + 1] << 8:04x}"
                                     for i in range(0, 16, 2))
                except KeyError:
                    words = "?"
                print(f"        ES={sel[0]:04x} CS={sel[1]:04x} SS={sel[2]:04x} "
                      f"DS={sel[3]:04x} SP={esp & 0xFFFF:04x} guest stack: {words}")
            if args.addr.startswith("guest:"):
                now = resolve(backend, syms, args.addr)
                if args.align:
                    now &= ~(args.length - 1)
                if now != addr:
                    print(f"        NOTE: guest page now resolves to "
                          f"0x{now:08x} -- the frame changed hands")
            for spec in args.peek:
                pspec, _, n = spec.rpartition(":")
                base = resolve(backend, syms, pspec)
                data = bytes(backend.read_memory(base, int(n, 0)))
                print(f"        peek 0x{base:08x} +{len(data)}:")
                for i in range(0, len(data), 16):
                    print(f"          {i:04x}  {data[i:i+16].hex(' ')}")
        if args.brk:
            clear_code_breakpoint(backend, addr)
        else:
            clear_write_watchpoint(backend, addr, args.length)
    finally:
        target.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
