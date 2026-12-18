#!/usr/bin/env python3
"""Every tool that opens the debug probe CLOSES it, on every way out.

WHY THIS EXISTS. gnwmanager's OpenOCDBackend.open() starts an openocd of its
own, and only close() stops it. A script that returns, sys.exit()s or raises
without closing leaves that process running after it, holding the ST-Link.
The next open() kills every openocd it finds, so in mid-session the leak did
not show; after the LAST command of a session it did: on 2026-12-18
`console_play.py restore-config` left one behind. save-config,
deploy_device.py, `sdcard.py --probe` and `dsk2dir.py --console` had the same
hole, and reset(), sd(), death and film leaked when a step before the close
raised. HardwareTarget.start() (probe.py, screenshot.py, the tests on
--target hardware) left its openocd running when anything after open()
failed -- a timeline with a mistyped button was enough -- and 18 callers
start() before the try whose finally stops them.

No target and no probe: gnwmanager is replaced by fakes that count open()
and close(), and each entry point is driven down its normal path, its
sys.exit()s and its exceptions. Every openocd started must be stopped
(close() at most once), and a backend whose open() FAILED must not be
closed at all: gnwmanager's
close() then raises an AssertionError that hides why the open failed.
Starting a process is an error here -- a child would import the REAL
gnwmanager, whose open() kills every openocd on the machine. Scratch goes
under build/run/ and is deleted on the way out.

    python3 tests/test_probe_release.py
"""
import argparse
import atexit
import os
import shutil
import subprocess
import sys
import types

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, "scripts"))

CONFIG = bytes(range(256)) + bytes(160)          # 416 B, like the card's
CREATED = []                                     # every fake backend made


class FakeProc:
    """The openocd an open() starts: close() or terminate() ends it."""

    def __init__(self):
        self.alive = True

    def poll(self):
        return None if self.alive else 0

    def terminate(self):
        self.alive = False

    def wait(self, timeout=None):
        return 0


class FakeBackend:
    fail_next = None        # a method name: the NEXT backend made fails there

    def __init__(self):
        self.opened = self.closed = 0
        self.calls = []             # what reached the device, in order
        self._openocd_process = None
        self.fail, FakeBackend.fail_next = FakeBackend.fail_next, None
        CREATED.append(self)

    def _step(self, name):
        self.calls.append(name)
        if self.fail == name:
            raise RuntimeError(f"fake probe: {name} failed")

    def open(self):
        self._step("open")
        self._openocd_process = FakeProc()  # gnwmanager launches, THEN connects
        self._step("connect")
        self.opened += 1
        return self

    def close(self):
        self.closed += 1
        if not self.opened:         # what gnwmanager's close() does too
            raise AssertionError("close() of a backend that never opened")
        if self.closed > 1:         # its socket is gone: EBADF
            raise OSError(9, "fake: a second close() of one backend")
        self._openocd_process.alive = False

    def halt(self):
        self._step("halt")

    def resume(self):
        self._step("resume")

    def reset_and_halt(self):
        self._step("reset_and_halt")

    def read_uint32(self, addr):
        self._step("read_uint32")
        return 0

    def write_uint32(self, addr, value):
        self._step("write_uint32")


class FakeGnW:
    files = {}
    listing = ""
    fail = ()

    def __init__(self, backend):
        self.backend = backend

    def _step(self, name):
        if name in FakeGnW.fail:
            raise RuntimeError(f"fake gnwmanager: {name} failed")

    def start_gnwmanager(self):
        self._step("start_gnwmanager")

    def sd_read_file(self, path):
        self._step("sd_read_file")
        return FakeGnW.files[path]

    def sd_write_file(self, path, data):
        self._step("sd_write_file")
        FakeGnW.files[path] = bytes(data)

    def sd_list_dir(self, path):
        self._step("sd_list_dir")
        return FakeGnW.listing

    def sd_unlink(self, path):
        self._step("sd_unlink")
        FakeGnW.files.pop(path, None)


class FakeGDBBackend:
    pass


def install_fakes():
    pkg = types.ModuleType("gnwmanager")
    pkg.__path__ = []
    gnw = types.ModuleType("gnwmanager.gnw")
    gnw.GnW = FakeGnW
    ocd = types.ModuleType("gnwmanager.ocdbackend")
    ocd.__path__ = []
    oob = types.ModuleType("gnwmanager.ocdbackend.openocd_backend")
    oob.OpenOCDBackend = FakeBackend
    gdb = types.ModuleType("gnwmanager.ocdbackend.gdb_backend")
    gdb.GDBBackend = FakeGDBBackend
    sys.modules.update({"gnwmanager": pkg, "gnwmanager.gnw": gnw,
                        "gnwmanager.ocdbackend": ocd,
                        "gnwmanager.ocdbackend.openocd_backend": oob,
                        "gnwmanager.ocdbackend.gdb_backend": gdb})

    def no_process(*a, **k):
        raise AssertionError("the code under test started a process: a child "
                             "imports the REAL gnwmanager, whose open() kills "
                             "every openocd on the machine")
    for name in ("run", "Popen", "call", "check_call", "check_output"):
        setattr(subprocess, name, no_process)


def run(fn):
    """fn() -> (the exception it ended with or None, the backends it made)."""
    FakeGnW.fail = ()
    first = len(CREATED)
    try:
        fn()
        end = None
    except BaseException as e:          # SystemExit is a way out too
        end = e
    return end, CREATED[first:]


def main():
    install_fakes()
    tmp = os.path.join(ROOT, "build", "run", f"probe-release-{os.getpid()}")
    atexit.register(shutil.rmtree, tmp, True)
    os.makedirs(os.path.join(tmp, "build"))
    here = os.getcwd()
    checks, fails = 0, []

    def expect(name, fn, ends, opens=True):
        """`ends`: None, an exception class, or ("exit", code or None).
        `opens`: whether the probe is meant to open at all."""
        nonlocal checks
        checks += 1
        end, made = run(fn)
        if isinstance(ends, tuple):
            ok_end = isinstance(end, SystemExit) and (
                ends[1] is None or end.code == ends[1])
        elif ends is None:
            ok_end = end is None
        else:
            ok_end = isinstance(end, ends) and not isinstance(end, AssertionError)
        opened = [b for b in made if b.opened]
        leaked = [b for b in made
                  if b._openocd_process and b._openocd_process.alive]
        twice = [b for b in made if b.closed > 1]
        masked = [b for b in made if not b.opened and b.closed]
        if opens and not opened:
            fails.append(f"{name}: never opened the probe -- the scenario is wrong")
        elif not opens and opened:
            fails.append(f"{name}: opened the probe when it should not have")
        elif leaked:
            fails.append(f"{name}: {len(leaked)} openocd(s) left running: "
                         f"they would outlive the script")
        elif twice:
            fails.append(f"{name}: a backend closed twice (gnwmanager: EBADF)")
        elif masked:
            fails.append(f"{name}: closed a backend whose open() failed -- "
                         f"gnwmanager's AssertionError would hide why")
        elif not ok_end:
            fails.append(f"{name}: ended with {end!r}, expected {ends!r}")
        else:
            print(f"  PASS: {name}")

    def failing(fn, what):
        def go():
            FakeGnW.fail = (what,)
            fn()
        return go

    def probe_fails(fn, where):
        def go():
            FakeBackend.fail_next = where
            fn()
        return go

    try:
        import console_play as cp
        cp.ORIG = os.path.join(tmp, "CONFIG.device-original")
        cp.BACKUP = os.path.join(tmp, "CONFIG.device-backup")
        cp.RUN = os.path.join(tmp, "console_play")
        cp.py = lambda *a, **k: subprocess.CompletedProcess(a, 0, "", "")

        FakeGnW.files = {"/CONFIG": CONFIG}
        expect("console_play save-config", lambda: cp.cmd_save_config(None), None)
        if open(cp.ORIG, "rb").read() != CONFIG:
            fails.append("save-config did not save the card's /CONFIG")
        expect("console_play save-config, the probe does not open",
               probe_fails(lambda: cp.cmd_save_config(None), "open"),
               RuntimeError, opens=False)
        expect("console_play save-config, the card read fails",
               failing(lambda: cp.cmd_save_config(None), "sd_read_file"),
               RuntimeError)
        expect("console_play restore-config",
               lambda: cp.cmd_restore_config(None), ("exit", 0))
        FakeGnW.files = {"/CONFIG": b"not the saved one"}
        expect("console_play restore-config, the read-back differs",
               lambda: cp.cmd_restore_config(None), ("exit", 1))
        expect("console_play restore-config, the card read fails",
               failing(lambda: cp.cmd_restore_config(None), "sd_read_file"),
               RuntimeError)
        expect("console_play sd(), gnwmanager does not start",
               failing(cp.sd, "start_gnwmanager"), RuntimeError)
        expect("console_play reset(), the reset fails",
               probe_fails(cp.reset, "reset_and_halt"), RuntimeError)
        FakeGnW.files = {"/CONFIG": CONFIG}
        expect("console_play status", lambda: cp.cmd_status(None), None)
        expect("console_play offsav, no off.sav", lambda: cp.cmd_offsav(None), None)
        FakeGnW.files["/data/off.sav"] = b"resume" * 10
        expect("console_play offsav", lambda: cp.cmd_offsav(None), None)
        if "/data/off.sav" in FakeGnW.files:
            fails.append("offsav did not remove /data/off.sav")

        import common.elf
        import probe_report
        common.elf.get_symbols = lambda elf: {"guest_exit_reason": 0x100,
                                              "guest_halted": 0x104}
        probe_report._read_death_site = lambda b, syms, ctx: None
        elf = argparse.Namespace(elf="fake.elf")
        expect("console_play death", lambda: cp.cmd_death(elf), None)
        expect("console_play death, the halt fails",
               probe_fails(lambda: cp.cmd_death(elf), "halt"), RuntimeError)

        def grab_fails(b, syms):
            raise RuntimeError("fake capture failed")
        cp._grab = grab_fails
        film = argparse.Namespace(elf="fake.elf", events="0.05 press a",
                                  at="0.1", outprefix=os.path.join(tmp, "f"))
        expect("console_play film, a capture fails",
               lambda: cp.cmd_film(film), RuntimeError)
        film = argparse.Namespace(elf="fake.elf", events="0.05 press a",
                                  at="soon", outprefix=os.path.join(tmp, "f"))
        expect("console_play film, a bad --at", lambda: cp.cmd_film(film),
               ValueError, opens=False)

        import dsk2dir
        out = os.path.join(tmp, "out")
        os.makedirs(os.path.join(out, "roms", "dos"))
        os.makedirs(os.path.join(out, "dos", "T"))
        for f in (os.path.join(out, "roms", "dos", "T.dos"),
                  os.path.join(out, "dos", "T", "T.EXE")):
            open(f, "wb").close()
        FakeGnW.listing = ""
        expect("dsk2dir --console", lambda: dsk2dir.push_console(out, ["T"]), None)
        expect("dsk2dir --console, the restart fails",
               probe_fails(lambda: dsk2dir.push_console(out, ["T"]),
                           "reset_and_halt"), RuntimeError)

        import scripts.deploy_device as dd
        os.chdir(tmp)                   # its build/CONFIG.device-backup is relative

        def deploy(*argv):
            def go():
                sys.argv = ["deploy_device.py", "--no-firmware", "--no-core", *argv]
                r = dd.main()
                if r:
                    raise SystemExit(r)
            return go

        with open(os.path.join("build", "CONFIG.device-backup"), "wb") as fh:
            fh.write(CONFIG)
        FakeGnW.files = {}
        expect("deploy_device --restore-config", deploy("--restore-config"), None)
        if FakeGnW.files.get("/CONFIG") != CONFIG:
            fails.append("deploy_device --restore-config did not write /CONFIG")
        FakeGnW.files, FakeGnW.listing = {"/CONFIG": CONFIG}, ""
        expect("deploy_device --preselect, the title is not on the card",
               deploy("--preselect", "NOPE.dos"), ("exit", None))
        expect("deploy_device --restore-config, the card write fails",
               failing(deploy("--restore-config"), "sd_write_file"), RuntimeError)
        expect("deploy_device, the probe does not open",
               probe_fails(deploy("--restore-config"), "open"),
               RuntimeError, opens=False)
        os.chdir(here)

        import scripts.sdcard as sc
        core = os.path.join(tmp, "core.bin")
        rom = os.path.join(tmp, "ROM.dsk")
        for f in (core, rom):
            open(f, "wb").close()

        def sdcard(fail):
            def go():
                def compose(manager, **kw):
                    if fail:
                        raise RuntimeError("fake compose failed")
                sc.compose = compose
                sys.argv = ["sdcard.py", "--probe", "--no-config",
                            "--core", core, "--rom", rom]
                r = sc.main()
                if r:
                    raise SystemExit(r)
            return go
        expect("sdcard.py --probe", sdcard(False), None)
        expect("sdcard.py --probe, the compose fails", sdcard(True), RuntimeError)
        expect("sdcard.py --probe, the probe does not open",
               probe_fails(sdcard(False), "open"), RuntimeError, opens=False)

        from scripts.common.target import HardwareTarget

        def hw(**kw):
            return HardwareTarget(None, **kw)

        def start_stop():
            t = hw(no_flash=True)
            t.start()
            t.stop()
            if CREATED[-1].calls != ["open", "connect"]:
                fails.append(f"HardwareTarget --no-flash is observe-only, but "
                             f"it did {CREATED[-1].calls}")
        expect("HardwareTarget --no-flash, start and stop", start_stop, None)
        expect("HardwareTarget, the probe does not open",
               probe_fails(lambda: hw(no_flash=True).start(), "open"),
               RuntimeError, opens=False)
        expect("HardwareTarget, openocd starts but does not connect",
               probe_fails(lambda: hw(no_flash=True).start(), "connect"),
               RuntimeError, opens=False)
        expect("HardwareTarget, a timeline file that is missing",
               lambda: hw(no_flash=True,
                          timeline=os.path.join(tmp, "missing.tl")).start(),
               OSError, opens=False)
        bad = os.path.join(tmp, "bad.tl")
        with open(bad, "w") as fh:
            fh.write("1 press strat\n")
        from scripts.common.timeline import TimelineError
        expect("HardwareTarget, a timeline with a mistyped button",
               lambda: hw(no_flash=True, timeline=bad).start(),
               TimelineError, opens=False)
        expect("HardwareTarget --hard-reset, the reset fails",
               probe_fails(lambda: hw(no_flash=True, hard_reset=True).start(),
                           "reset_and_halt"), RuntimeError)
        expect("HardwareTarget, gnwmanager does not start",
               failing(lambda: hw().start(), "start_gnwmanager"), RuntimeError)

        def caller_stops_too():         # start() inside the caller's try
            t = hw(no_flash=True, hard_reset=True)
            FakeBackend.fail_next = "reset_and_halt"
            try:
                t.start()
            finally:
                t.stop()
        expect("HardwareTarget, a failed start stopped twice", caller_stops_too,
               RuntimeError)

        class BadPlayer:
            def stop(self):
                raise RuntimeError("fake: the player's stop failed")

            def report(self):
                return ""

        def player_fails():
            t = hw(no_flash=True)
            t.start()
            t.player = BadPlayer()
            t.stop()
        expect("HardwareTarget stop(), the player's stop fails", player_fails,
               RuntimeError)

        class FakeTarget:
            stops = 0
            backend = None

            def start(self):
                pass

            def stop(self):
                FakeTarget.stops += 1

        def no_symbols(*a, **k):
            raise RuntimeError("fake: no symbols")
        import probe_report
        import profile_all
        def magic_only(*a, **k):
            return {"core_magic": 0x24000000}, {}
        for mod in (probe_report, profile_all):
            mod.open_target = lambda args, image: FakeTarget()
            mod.wait_for_value = lambda *a, **k: False
            for how, loader, ends in (("the symbols do not load", no_symbols,
                                       RuntimeError),
                                      ("the core never starts", magic_only,
                                       SystemExit)):
                checks += 1
                mod.load_symbol_maps = loader
                FakeTarget.stops = 0
                end, _ = run(lambda: mod.boot(argparse.Namespace(
                    firmware_dir=tmp, sd=None), None))
                name = f"{mod.__name__}.boot(), {how}"
                if not isinstance(end, ends) or FakeTarget.stops != 1:
                    fails.append(f"{name}: ended {end!r}, target stopped "
                                 f"{FakeTarget.stops} time(s), expected once")
                else:
                    print(f"  PASS: {name}")
    finally:
        os.chdir(here)
        shutil.rmtree(tmp, ignore_errors=True)

    for f in fails:
        print(f"  FAIL: {f}")
    if fails:
        sys.exit(f"FAIL: {len(fails)} of {checks} checks")
    print(f"PASS: {checks} checks")


if __name__ == "__main__":
    main()
