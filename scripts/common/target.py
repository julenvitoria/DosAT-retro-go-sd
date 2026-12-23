"""
One target abstraction for every tier.

This replaces what used to be four modules -- runner.py, qemu_runner.py,
hardware_runner.py and retrogo_runner.py -- which duplicated launch, symbol and
SD handling three times over and left the retro-go path unable to run on
hardware at all.

Two ideas make one module enough:

  * WHAT boots is an Image: bank1/bank2/extflash/sdcard. The bare-metal CPU
    harness and the retro-go firmware differ only in which bytes those are.
  * WHERE it boots is a Target: GwemuTarget (EmuBackend, a GDBBackend) or
    HardwareTarget (OpenOCDBackend). Past `.open()` they behave identically, which is exactly
    why one test script can drive both.

SD card access goes through scripts/common/sdcard.py, which already models the
three real paths: mcopy into an image (gwemu), sd_write_file over the probe
(device, incremental), and a plain copy to a mounted block device (device, bulk
-- repackaging DOS ROMs).
"""

import atexit
import json
import os
import shutil
import socket
import subprocess
import threading
import time
from dataclasses import dataclass

from gnwmanager.gnw import GnW
from gnwmanager.ocdbackend.gdb_backend import GDBBackend
from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend

from .panel import reset_and_halt
from .sdcard import (HardwarePhysicalSDCardManager, HardwareProbeSDCardManager,
                     QemuSDCardManager)
from .timeline import (ShadowWordPlayer, TimelineError, parse,
                       quit_time as timeline_quit)

# gwemu key map (gnw-input.ini), per the firmware's docs/gwemu.md.
KEYS = {
    "A": "x", "B": "z", "GAME": "g", "TIME": "t",
    "PAUSE": "esc", "POWER": "p", "START": "ret", "SELECT": "shift_r",
    "UP": "up", "DOWN": "down", "LEFT": "left", "RIGHT": "right",
}
HOLD_MS = 600   # 200 is too short for the launcher to register; do not lower

BANK_SIZE = 256 * 1024   # gwemu refuses anything else

# Run scratch lives in the PROJECT, never /tmp. Each gwemu run copies the SD
# image and extflash (100s of MB) into its own directory; on a tmpfs box that
# is RAM, and leaking a few dozen runs fills it. Always deleted -- pass
# keep_temp / --keep-temp only when you need the artifacts to look at.
RUN_ROOT = os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "build", "run")


def _make_run_dir():
    os.makedirs(RUN_ROOT, exist_ok=True)
    d = os.path.join(os.path.abspath(RUN_ROOT), f"gwemu-{os.getpid()}-{id(object())}")
    os.makedirs(d, exist_ok=True)
    return d


def _free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("", 0))
        return s.getsockname()[1]


class _PipeSocket:
    """Socket-shaped adapter for QEMU's GDB stdio chardev."""

    def __init__(self, proc):
        self.proc = proc

    def sendall(self, data):
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def makefile(self, mode, buffering=-1):
        return self.proc.stdout

    def close(self):
        for stream in (self.proc.stdin, self.proc.stdout):
            try:
                stream.close()
            except OSError:
                pass


class EmuBackend(GDBBackend):
    """GDBBackend whose small 32-bit writes change the target's word ONCE.

    gwemu moves the bytes of an 'M' packet with memmove(), and glibc moves four
    bytes with two stores of the same word. A harness polling `run_flag` is
    another thread: preempt the host between the two, and the case runs, clears
    the flag, finds it set again and runs ON from where it stopped. Seen once on
    2026-12-17 (test_alu_fuzz: CX one less and SP two less, which is what the
    bytes behind its HLT do) and reproduced outside gwemu: 7 writes in 20 M seen
    twice, none in 20 M with a single byte. So a small value goes out in two
    packets, its low byte last and alone. RAM only: a register wants its word in
    one access.
    """

    def write_uint32(self, addr, val):
        if 0 < val < 0x100 and addr < 0x40000000:
            self.write_memory(addr + 1, bytes(3))
            self.write_memory(addr, bytes([val]))
        else:
            super().write_uint32(addr, val)

    def open(self):
        """Connect, and leave the CPU HALTED the way gwemu started it (-S).

        GDBBackend.open() resumes the target "to match physical probe
        behavior". Under gwemu that started the firmware the moment the backend
        connected, so GwemuTarget._start ran its reset-time steps against a
        firmware already booting: _check_time_pin read a GPIO the firmware was
        driving, and _boot_bank2's register writes -- each one halting and
        resuming a target the backend believed was running -- sent a firmware
        that had run for milliseconds back to its reset handler, with SysTick
        and its peripherals half set up. On the console's own bank-2 build
        (v2.0.0-rc2-6, 2026-12-23) 7 of 38 boots hung in HAL_Delay or hard-
        faulted that way, against 0 of 28 entering through bank 1's vectors.
        _start resumes once those steps are done.
        """
        self.resume = lambda: None      # shadows the resume GDBBackend.open() sends
        try:
            return super().open()
        finally:
            del self.resume


class GDBPipeBackend(EmuBackend):
    """GDB remote protocol over pipes, for sandboxes that deny local sockets."""

    def __init__(self, proc):
        super().__init__()
        self.proc = proc

    def open(self):
        self._socket = _PipeSocket(self.proc)
        self._sock_file = self._socket.makefile("rb", buffering=8192)
        try:
            self._send_command(b"qSupported:multiprocess+;xmlRegisters=i386;qRelocInsn+")
        except Exception:
            # The normal backend deliberately tolerates a stub without
            # qSupported. Pipe transport has the same compatibility rule.
            pass
        # Left HALTED, like EmuBackend.open(): GwemuTarget._start resumes.
        return self


@dataclass
class Image:
    """The bytes to boot. bank1/bank2 are internal flash; the rest optional."""
    bank1: str
    bank2: str = ""
    extflash: str = ""
    sdcard: str = ""
    elf: str = ""            # for symbol lookup
    intflash_bank: int = 1   # which bank the firmware was LINKED for
    intflash: str = ""       # HARDWARE image; see hw_primary

    @property
    def hw_primary(self):
        """The image to write to a real device's internal flash.

        NOT the same file as `primary`. The build emits
        gw_retro_go_intflash.bin for silicon and qemu_bank{1,2}.bin for gwemu;
        the qemu banks are PADDED OUT to a full 256 KB bank so the emulator can
        map them. Flashing the padded twin writes 35 KB of padding over the
        rest of the bank, and is not what a working hardware flash does.
        """
        return self.intflash or self.primary

    @property
    def primary(self):
        """The bank image that actually carries the firmware."""
        return self.bank2 if self.intflash_bank == 2 else self.bank1


def bare_metal_image(elf="test_core.elf", bin_="test_core_intflash.bin"):
    """Tier 1: our own bare-metal harness, no SD, no extflash needed."""
    return Image(bank1=bin_, elf=elf, intflash_bank=1)


def timeline_quit_time(path):
    """Seconds until a timeline's `quit` event, or None if it has none.

    A test that polls the target for longer than this outlives gwemu: the
    process exits on `quit` and the next backend read fails with "Connection
    closed by remote", which reads as a target fault rather than a harness
    bug. Callers clamp their waits with this instead of hardcoding a duration
    that silently goes stale when the timeline changes.
    """
    try:
        return timeline_quit(parse(path))
    except (OSError, TimelineError):
        return None


class QMP:
    """Minimal QMP client. Used for screendump; input goes via timelines."""


    def __init__(self, port, timeout=20.0):
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            try:
                self.sock = socket.create_connection(("localhost", port), 2.0)
                break
            except OSError as exc:
                last = exc
                time.sleep(0.2)
        else:
            raise RuntimeError(f"could not reach QMP on {port}: {last}")
        self.f = self.sock.makefile("rw", encoding="utf-8", newline="\n")
        self._read()
        self._cmd("qmp_capabilities")

    def _read(self):
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError("QMP closed")
            msg = json.loads(line)
            if "event" in msg:
                continue
            return msg

    def _cmd(self, execute, **args):
        payload = {"execute": execute}
        if args:
            payload["arguments"] = args
        self.f.write(json.dumps(payload) + "\n")
        self.f.flush()
        return self._read()

    def send_key(self, name, hold_ms=HOLD_MS):
        return self._cmd("send-key",
                         keys=[{"type": "qcode", "data": KEYS[name.upper()]}],
                         **{"hold-time": hold_ms})

    def screendump(self, path):
        return self._cmd("screendump", filename=os.path.abspath(path))

    def close(self):
        try:
            self.f.close()
            self.sock.close()
        except Exception:
            pass


class _SerialBackend:
    """Serialise every backend call behind one lock.

    A timeline is delivered from its own thread while the harness keeps polling
    memory on the main one, and both go down a SINGLE socket (OpenOCD's, or
    gwemu's gdbstub: seen there 2026-12-17, a read answered b'OK'). Interleaving
    two request/response exchanges on it desynchronises the link and the failure
    looks like a corrupted read, not a race. Every attribute access is wrapped,
    so nothing has to remember to take the lock. An RLock: a test may put a
    function of its own in place of a call, and it calls the backend again.
    """

    def __init__(self, inner, lock):
        object.__setattr__(self, "_inner", inner)
        object.__setattr__(self, "_lock", lock)

    def __getattr__(self, name):
        attr = getattr(self._inner, name)
        if not callable(attr):
            return attr
        lock = self._lock

        def locked(*a, **kw):
            with lock:
                return attr(*a, **kw)
        return locked

    def __setattr__(self, name, value):
        setattr(self._inner, name, value)


class Target:
    """Common surface: .backend, .sdcard, start(), stop()."""

    # gwemu replays a .tl itself (GNW_TIMELINE); hardware needs a player.
    timeline_is_builtin = False

    def __init__(self, image):
        self.image = image
        self.backend = None
        self.sdcard = None
        self.player = None

    def start(self):
        raise NotImplementedError

    def stop(self):
        raise NotImplementedError

    def collect_artifacts(self, dest="build/artifacts"):
        return []


class GwemuTarget(Target):
    """Boot an Image under gwemu."""

    timeline_is_builtin = True

    def __init__(self, image, display=False, audio=False, icount=None,
                 timeline=None, record=None, port=None, qmp_port=None,
                 keep_temp=False, stdio_gdb=False):
        super().__init__(image)
        self.display = display
        self.audio = audio
        self.icount = icount
        self.timeline = timeline
        self.record = record
        self.stdio_gdb = stdio_gdb
        self.port = port or (None if stdio_gdb else _free_port())
        self.qmp_port = qmp_port or (None if stdio_gdb else _free_port())
        self.proc = None
        self.qmp = None
        self.keep_temp = keep_temp
        # A path to copy the run's card to when it stops: gwemu writes to its
        # own copy in the run dir, which stop() deletes. For a test that boots
        # a second time on what the first boot left (a savestate, a file).
        self.card_out = None
        self.flash_out = None
        # Isolate: gwemu hardcodes relative image names, and concurrent runs out
        # of one directory corrupt each other (docs/04 §3).
        self.tmpdir = _make_run_dir()
        # Belt and braces: if a harness dies before stop(), still clean up.
        atexit.register(self._cleanup)

    def _pad_bank(self, src, name):
        dst = os.path.join(self.tmpdir, name)
        data = b""
        if src and os.path.exists(src):
            with open(src, "rb") as fh:
                data = fh.read()
        if len(data) > BANK_SIZE:
            raise RuntimeError(f"{src} is {len(data)}B, larger than a bank")
        with open(dst, "wb") as fh:
            fh.write(data.ljust(BANK_SIZE, b"\x00"))
        return dst

    def start(self):
        try:
            self._start()
        except Exception:
            self.stop()          # never leave a populated run dir behind
            raise

    def _start(self):
        img = self.image
        self._pad_bank(img.bank1, "qemu_bank1.bin")
        self._pad_bank(img.bank2, "qemu_bank2.bin")
        for src, name in ((img.extflash, "extflash.bin"),
                          (img.sdcard, "sdcard.img")):
            if src and os.path.exists(src):
                shutil.copy(src, os.path.join(self.tmpdir, name))

        cmd = ["gwemu", "-machine", "gnw-h7b0",
               "-global", "gnw-h7b0-soc.bank1-image=qemu_bank1.bin",
               "-global", "gnw-h7b0-soc.bank2-image=qemu_bank2.bin"]
        if os.path.exists(os.path.join(self.tmpdir, "extflash.bin")):
            cmd += ["-global", "gnw-h7b0-soc.extflash-image=extflash.bin"]
        # Silent by default: these run in the background repeatedly.
        # sdl3, not sdl: gwemu is built against SDL3 and the older backend
        # name makes it fail SDL audio init and exit before QMP ever opens.
        # --audio-wav: gwemu's own `wav` backend records exactly what the
        # emulated SAI1 plays, paced by the emulated clock -- the device's
        # output stream, independent of how slowly the host runs.
        if isinstance(self.audio, str):
            dev = "wav,id=snd0,path=" + os.path.abspath(self.audio)
        else:
            dev = "sdl3,id=snd0" if self.audio else "none,id=snd0"
        cmd += ["-audiodev", dev,
                "-global", "gnw-h7b0-sai1.audiodev=snd0"]
        if os.path.exists(os.path.join(self.tmpdir, "sdcard.img")):
            cmd += ["-drive", "if=sd,format=raw,file=sdcard.img"]
        cmd += ["-display", "gwemu" if self.display else "none"]
        if self.stdio_gdb:
            cmd += ["-gdb", "stdio", "-S"]
        else:
            cmd += ["-qmp", f"tcp:localhost:{self.qmp_port},server=on,wait=off",
                    "-gdb", f"tcp::{self.port}", "-S"]
        if self.icount is not None:
            # Without -icount, virtual time follows host wall-clock and DWT
            # counts vary ~14% run to run. See docs/06.
            cmd += ["-icount", f"shift={self.icount},align=off,sleep=off"]

        # Pipe mode has no QMP, so use the timeline's own quit event as the
        # process lifetime bound instead of leaving a background emulator.
        if self.stdio_gdb and not self.timeline:
            env_timeline = os.path.join(os.path.dirname(__file__), "..", "..",
                                        "timelines", "probe-quit.tl")
            self.timeline = os.path.abspath(env_timeline)

        env = dict(os.environ)
        if self.timeline:
            tl = os.path.abspath(self.timeline)
            if not os.path.exists(tl):
                raise RuntimeError(f"timeline not found: {tl}")
            env["GNW_TIMELINE"] = tl
        if self.record:
            # GNW_TIMELINE_RECORD captures an interactive session to a .tl file.
            # gwemu writes it on exit, so the run must END CLEANLY -- a killed
            # process leaves nothing. Needs the SDL window: there is no way to
            # record headlessly, because the whole point is capturing real
            # button presses. docs/gwemu.md notes the .tl grammar has never been
            # confirmed by reading the source, so a recorded file is also the
            # reference for the syntax.
            rec = os.path.abspath(self.record)
            os.makedirs(os.path.dirname(rec) or ".", exist_ok=True)
            env["GNW_TIMELINE_RECORD"] = rec
            print(f"recording timeline to {rec} -- quit gwemu cleanly to save it")

        self.proc = subprocess.Popen(
            cmd, cwd=self.tmpdir, env=env,
            stdin=subprocess.PIPE if self.stdio_gdb else None,
            stdout=subprocess.PIPE if self.stdio_gdb else None)
        time.sleep(1.0)
        if self.stdio_gdb:
            self.qmp = None
            backend = GDBPipeBackend(self.proc)
        else:
            self.qmp = QMP(self.qmp_port)
            backend = EmuBackend(host="localhost", port=self.port)
        # Serialised like the console's: test_timeline plays its buttons from
        # a thread while it polls, and two exchanges on one socket cross.
        self.backend = _SerialBackend(backend, threading.RLock())
        self.backend.open()
        self.sdcard = QemuSDCardManager(os.path.join(self.tmpdir, "sdcard.img"))
        self._check_time_pin()
        if img.intflash_bank == 2:
            self._boot_bank2()
        self.backend.resume()

    BANK2_BASE = 0x08100000

    def _boot_bank2(self):
        """Start a bank-2 (dual-boot) firmware the way the device runs it.

        On the device the PATCHED stock firmware in bank 1 jumps to bank 2.
        gwemu always resets into bank 1 (init-nsvtor), and the bank-1 image
        here is the unpatched stock backup, which would just boot Zelda/Mario.
        So do what HardwareTarget._start_firmware does over the probe: load
        MSP/PC from bank 2's vector table while halted (-S). The firmware's
        own SystemInit sets VTOR from there.
        """
        sp = self.backend.read_uint32(self.BANK2_BASE)
        pc = self.backend.read_uint32(self.BANK2_BASE + 4)
        if not (0x08100000 <= pc < 0x08140000):
            raise RuntimeError(f"bank 2 holds no firmware (reset vector {pc:#010x})")
        self.backend.write_register("msp", sp)
        self.backend.write_register("pc", pc)
        print(f"booting bank 2: msp={sp:#010x} pc={pc:#010x}")

    # GPIOC input data register. TIME is PC5 on this board (retro-go main.h).
    GPIOC_IDR = 0x58020810

    def _check_time_pin(self):
        """Refuse a gwemu that holds PC5 low.

        gwemu a35a9b9acc (2026-08-19) modelled the board as TIME-on-PA2 and held
        PC5 low as a charger PGOOD sense; our retro-go reads TIME from PC5, so it
        saw TIME held from reset, skipped auto-launch and ate every key -- tier 2
        was down for two months and every symptom looked like ours. gwemu has
        since gone back to TIME=PC5 / PGOOD=PA2 (verified on its 2026-10-10
        tree), so a run that still reads PC5 low at reset is a STALE gwemu, and
        it is stopped here instead of producing a black screen to debug.
        Read while halted (-S): nothing has pressed anything yet. Set
        GWEMU_ALLOW_PC5_LOW=1 to run anyway.
        """
        try:
            idr = self.backend.read_uint32(self.GPIOC_IDR)
        except Exception as e:          # an unreadable register is not a verdict
            print(f"warning: could not read GPIOC_IDR ({e}); TIME-pin check skipped")
            return
        if idr & (1 << 5):
            return
        msg = (f"gwemu holds PC5 (TIME) low at reset (GPIOC_IDR={idr:#06x}): this is "
               "the stale TIME-on-PA2 gwemu (a35a9b9acc, 2026-08-19). retro-go will "
               "see TIME held and launch nothing. Update gwemu (TOOLING.md, 'gwemu "
               "version'), or set GWEMU_ALLOW_PC5_LOW=1.")
        if os.environ.get("GWEMU_ALLOW_PC5_LOW") == "1":
            print("warning: " + msg)
            return
        self.stop()
        raise RuntimeError(msg)

    def press(self, *names, delay=0.5):
        for n in names:
            self.qmp.send_key(n)
            time.sleep(delay)

    def collect_artifacts(self, dest="build/artifacts"):
        os.makedirs(dest, exist_ok=True)
        out = []
        for name in sorted(os.listdir(self.tmpdir)):
            if name.endswith((".png", ".ppm")):
                shutil.copy(os.path.join(self.tmpdir, name),
                            os.path.join(dest, name))
                out.append(os.path.join(dest, name))
        if out:
            print(f"artifacts -> {dest}/ ({len(out)} files)")
        return out

    def _cleanup(self):
        if self.keep_temp or not self.tmpdir:
            return
        shutil.rmtree(self.tmpdir, ignore_errors=True)
        self.tmpdir = None

    def stop(self):
        try:
            if self.qmp:
                self.qmp.close()
            if self.backend:
                self.backend.close()
            if self.proc:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=5)
        finally:
            card = self.tmpdir and os.path.join(self.tmpdir, "sdcard.img")
            if self.card_out and card and os.path.exists(card):
                shutil.copy(card, self.card_out)
            flash = self.tmpdir and os.path.join(self.tmpdir, "extflash.bin")
            if self.flash_out and flash and os.path.exists(flash):
                shutil.copy(flash, self.flash_out)
            if self.keep_temp:
                print(f"kept run dir: {self.tmpdir}")
            self._cleanup()

    # Context-manager form so cleanup is structural, not remembered.
    def __enter__(self):
        self.start()
        return self

    def __exit__(self, *exc):
        self.stop()
        return False


class HardwareTarget(Target):
    """Boot an Image on the real device over a debug probe."""

    def __init__(self, image, physical_sdcard=None, no_flash=False,
                 hard_reset=False, erase_first=False, precise_faults=False,
                 timeline=None):
        super().__init__(image)
        self.physical_sdcard = physical_sdcard
        self.no_flash = no_flash
        self.hard_reset = hard_reset
        self.erase_first = erase_first
        self.precise_faults = precise_faults
        # The SAME --timeline file gwemu replays internally. Here it is played
        # back by writing the REMOTE_INPUT shadow word over the probe, so a
        # test does not have to know which tier it is on. Needs a firmware
        # built with REMOTE_INPUT=1 (scripts/common/retrogo_build.py).
        self.timeline = timeline
        self._events = None
        self.gnw = None

    def start(self):
        # A timeline that does not parse fails HERE, before the probe opens.
        self._events = parse(self.timeline) if self.timeline else None
        print("Attaching to hardware via OpenOCD...")
        self.backend = _SerialBackend(OpenOCDBackend(), threading.RLock())
        try:
            self.backend.open()
            self._attach()
        except BaseException:
            # open() starts an openocd -- even when it then fails to connect
            # -- and 18 callers start() BEFORE the try whose finally stops
            # them: a failure from here on is ours to clean up, or that
            # openocd outlives the script and holds the ST-Link
            # (tests/test_probe_release.py).
            self.stop()
            raise

    def _attach(self):
        """Everything start() does once the probe is open."""
        # OBSERVE-ONLY: attach without disturbing what is running.
        #
        # gnw.start_gnwmanager() is NOT a passive handshake -- it does
        # reset_and_halt(), loads gnwmanager's own firmware into RAM and jumps
        # to it, i.e. it destroys the running application. It is needed only to
        # flash and to reach the SD card; reading memory, registers, the LTDC
        # registers and the framebuffer needs nothing but an attached probe.
        # Starting it unconditionally is why reading a benchmark's result used
        # to restart the benchmark.
        if getattr(self, "no_flash", False):
            # --no-flash --hard-reset = reboot what is already on the device,
            # touching no flash at all. Needed because REPROGRAMMING is itself
            # destructive on this part (see erase_first): once a good image is
            # on there, the way to boot it is a reset, not another flash.
            if self.hard_reset:
                print("--no-flash --hard-reset: resetting the device, "
                      "leaving flash untouched")
                reset_and_halt(self.backend)
                if self.precise_faults:
                    self._enable_precise_faults()
                self.backend.resume()
                self._start_timeline()
                return
            print("--no-flash: observing the device WITHOUT reset "
                  "(no gnwmanager, no flash, no SD)")
            self._start_timeline()
            return

        self.gnw = GnW(self.backend)
        self.gnw.start_gnwmanager()

        # Flash the bank the image was LINKED for. A bank-2 firmware written to
        # bank 1 boots nothing, and this used to be hardcoded to bank 1.
        bank = self.image.intflash_bank
        src = self.image.hw_primary
        # ERASE BEFORE PROGRAM. On STM32H7 the flash is ECC-protected in
        # 128-bit words: programming a word that was not erased first leaves an
        # UNCORRECTABLE ECC error, and reading that word raises a BUS FAULT --
        # imprecise, so it reports no address, and it survives reflashing
        # because the bad word is simply reprogrammed over again. A debugger
        # read-back can still compare equal while an instruction fetch faults,
        # which makes it look like the image is fine.
        if self.erase_first:
            with open(src, "rb") as fh:
                nbytes = len(fh.read())
            print(f"Erasing bank {bank} ({nbytes} bytes) before programming...")
            self.gnw.erase(bank, 0, nbytes)

        print(f"Flashing {src} to internal flash bank {bank}...")
        with open(src, "rb") as fh:
            self.gnw.flash(bank, 0, fh.read())

        self.sdcard = (HardwarePhysicalSDCardManager(self.physical_sdcard)
                       if self.physical_sdcard
                       else HardwareProbeSDCardManager(self.gnw))

        self._start_firmware()
        self._start_timeline()


    # SCB->CCR bit 1 (DISDEFWBUF) turns off the write buffer, which makes bus
    # faults PRECISE: BFAR and the stacked PC then point at the instruction
    # that actually faulted. Without it an imprecise fault reports no address
    # at all -- which is why a boot fault here could not be localised. Costs
    # performance, so it is a diagnostic switch, not a default. Must be set
    # while halted BEFORE the faulting code runs.
    CCR_ADDR = 0xE000ED14
    DISDEFWBUF = 1 << 1

    def _enable_precise_faults(self):
        ccr = self.backend.read_uint32(self.CCR_ADDR)
        self.backend.write_uint32(self.CCR_ADDR, ccr | self.DISDEFWBUF)
        got = self.backend.read_uint32(self.CCR_ADDR)
        print(f"precise faults: SCB->CCR 0x{ccr:08x} -> 0x{got:08x} "
              f"(DISDEFWBUF {'set' if got & self.DISDEFWBUF else 'FAILED'})")

    def _start_firmware(self):
        """Boot the flashed firmware, the way `gnwmanager start` does it.

        A plain reset_and_halt()+resume() is NOT enough once gnwmanager's stub
        has been loaded, and that is what this used to do: it resumed into
        whatever state the stub left rather than into the firmware, so the
        device sat there not booting after a flash that had actually written
        the right bytes. gnwmanager's own `start` subcommand is explicit about
        it ("Do NOT start gnwmanager") -- it reloads MSP and PC from the
        target bank's vector table before resuming.
        """
        # A TRUE hardware reset, when asked for. The MSP/PC route below is a
        # jump to the reset vector, NOT a reset: every peripheral (OCTOSPI,
        # LTDC, SDMMC) keeps the configuration the previous session left, and
        # SystemInit then reprograms the clocks underneath them. A write still
        # buffered in a peripheral that way surfaces as an IMPRECISE bus fault
        # at the first `dsb` in SystemInit's D-cache invalidate loop -- early
        # enough that the backlight never comes on, and impossible to localise
        # because imprecise faults do not report an address. Use this when the
        # device must start from the same state a power cycle gives it.
        if self.hard_reset:
            print("hard reset: resetting the CPU and every peripheral")
            reset_and_halt(self.backend)
            self.gnw.reset_context_counter()
            if self.precise_faults:
                self._enable_precise_faults()
            self.backend.resume()
            return

        base = 0x08100000 if self.image.intflash_bank == 2 else 0x08000000
        reset_and_halt(self.backend)
        self.gnw.reset_context_counter()
        self.backend.write_register("msp", self.gnw.read_uint32(base))
        self.backend.write_register("pc", self.gnw.read_uint32(base + 4))
        self.backend.resume()

    def _start_timeline(self):
        """Begin replaying --timeline over the probe, from THIS instant.

        t0 is the moment the firmware was released to run, which is the same
        origin gwemu uses for the file it replays internally -- so a timeline
        recorded under gwemu lines up on silicon without being rewritten.
        Playback runs on its own thread; the harness keeps its main thread.
        """
        if not self.timeline:
            return
        events = self._events if self._events is not None else parse(self.timeline)
        self.player = ShadowWordPlayer(self.backend, events)
        print(f"[timeline] replaying {self.timeline} on hardware "
              f"(needs a REMOTE_INPUT=1 firmware)")
        self.player.start()

    def stop(self):
        try:
            if self.player:
                self.player.stop()
                print(self.player.report())
        finally:
            # The openocd dies whatever the player did; twice is harmless.
            proc = getattr(self.backend, "_openocd_process", None)
            if proc and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()         # an openocd wedged on USB
                    proc.wait()


def add_target_args(parser):
    """Shared CLI surface. Every harness gets the same switches."""
    # "qemu" is accepted as an alias for "gwemu": existing harnesses and docs
    # use it, and the emulator is a QEMU fork.
    parser.add_argument("--target", choices=["gwemu", "qemu", "hardware"],
                        default="gwemu", help="where to run")
    parser.add_argument("--gui", action="store_true",
                        help="show the gwemu window")
    parser.add_argument("--audio", action="store_true",
                        help="enable host audio (silent by default)")
    parser.add_argument("--audio-wav", default=None, metavar="FILE",
                        help="gwemu: record the emulated SAI output to a WAV "
                             "(what the panel's speaker would play)")
    parser.add_argument("--icount", default=None,
                        help="gwemu -icount shift; makes DWT counts "
                             "reproducible (see docs/06)")
    parser.add_argument("--timeline", default=None,
                        help="input timeline (.tl) to replay. gwemu replays it "
                             "itself; on hardware it is injected through the "
                             "REMOTE_INPUT shadow word, so the same file drives "
                             "both tiers")
    parser.add_argument("--record", default=None, metavar="FILE.tl",
                        help="RECORD an input timeline from an interactive "
                             "session. Implies a window; quit gwemu cleanly or "
                             "nothing is written")
    parser.add_argument("--physical-sdcard", default=None,
                        help="mounted SD path for bulk hardware copies")
    parser.add_argument("--precise-faults", action="store_true",
                        help="disable the write buffer (SCB->CCR DISDEFWBUF) "
                             "at reset so bus faults are PRECISE and BFAR/PC "
                             "identify the faulting instruction. Slower; use "
                             "it to localise an imprecise fault")
    parser.add_argument("--erase-first", action="store_true",
                        help="erase internal flash before programming it. "
                             "Programming H7 flash that was not erased leaves "
                             "an uncorrectable ECC error whose READ raises a "
                             "bus fault -- and which survives reflashing")
    parser.add_argument("--hard-reset", action="store_true",
                        help="start the device with a REAL reset (CPU and "
                             "peripherals) instead of jumping to the reset "
                             "vector. Use when peripheral state left by a "
                             "previous session may be poisoning the boot")
    parser.add_argument("--no-flash", action="store_true",
                        help="attach to hardware WITHOUT flashing or resetting "
                             "-- observe what is already running")
    parser.add_argument("--keep-temp", action="store_true",
                        help="keep the run directory under build/run/ for "
                             "analysis (deleted by default -- each run copies "
                             "the SD image and extflash)")
    parser.add_argument("--stdio-gdb", action="store_true",
                        help="use gwemu GDB over subprocess pipes when local "
                             "sockets are unavailable")


def open_target(args, image):
    """Build the Target an argparse namespace asks for."""
    if getattr(args, "target", "gwemu") == "hardware":
        return HardwareTarget(image, physical_sdcard=args.physical_sdcard,
                              no_flash=getattr(args, "no_flash", False),
                              hard_reset=getattr(args, "hard_reset", False),
                              erase_first=getattr(args, "erase_first", False),
                              precise_faults=getattr(args, "precise_faults",
                                                     False),
                              timeline=getattr(args, "timeline", None))
    return GwemuTarget(image, display=getattr(args, "gui", False),
                       audio=(getattr(args, "audio_wav", None)
                              or getattr(args, "audio", False)),
                       icount=getattr(args, "icount", None),
                       timeline=getattr(args, "timeline", None),
                       record=getattr(args, "record", None),
                       keep_temp=getattr(args, "keep_temp", False),
                       stdio_gdb=getattr(args, "stdio_gdb", False))


def linked_bank(intflash_bin):
    """Which internal-flash bank a retro-go intflash image was LINKED for,
    read from its reset vector (bank 1 = 0x080xxxxx, bank 2 = 0x081xxxxx).
    Reading it from the image means the run can never boot a bank-2 build
    from bank 1 (which boots nothing) because a flag was forgotten."""
    import struct
    with open(intflash_bin, "rb") as fh:
        head = fh.read(8)
    if len(head) < 8:
        return 1
    pc = struct.unpack("<I", head[4:8])[0]
    return 2 if 0x08100000 <= pc < 0x08200000 else 1
