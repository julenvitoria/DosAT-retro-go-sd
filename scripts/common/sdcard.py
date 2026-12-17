"""
SD card access and content composition.

Three destinations, one interface -- which is the whole reason this is Python
and not mtools calls in a Makefile:

  * QemuSDCardManager           mcopy into an image file (gwemu)
  * HardwareProbeSDCardManager  sd_write_file over the debug probe (sdpush)
  * HardwarePhysicalSDCardManager  copy to a mounted block device (bulk --
                                repackaging DOS ROMs)

`compose()` describes WHAT belongs on the card; the manager decides WHERE it
goes. That split is what lets the same content reach an emulator image, a
running device, and a card in a reader without three copies of the recipe.
"""

import os
import shutil
import subprocess

# The firmware expects an MBR with a FAT32 primary partition starting at 1 MiB.
# mtools addresses that as `img@@1M`. A bare filesystem image is simply not
# found -- the launcher boots to an empty carousel with no error at all.
MTOOLS_PARTITION_OFFSET = "@@1M"


class SDCardManager:
    def push_file(self, local_path, remote_path):
        raise NotImplementedError

    def mkdir(self, remote_path):
        """Create a directory. Must tolerate it already existing."""
        raise NotImplementedError

    def remove(self, remote_path):
        """Delete a file. Must tolerate it being absent.

        Needed because composing onto an EXISTING card is not the same as
        composing onto a fresh one: whatever the last run left behind is still
        there. /CONFIG is the one that bites -- it preselects a ROM.
        """
        raise NotImplementedError


class QemuSDCardManager(SDCardManager):
    """An SD image file, reached with mtools."""

    def __init__(self, img_path, partition_offset=MTOOLS_PARTITION_OFFSET):
        self.img_path = img_path
        # Callers holding a bare (unpartitioned) image pass "".
        self.spec = f"{img_path}{partition_offset}"

    def push_file(self, local_path, remote_path):
        print(f"[SD image] {local_path} -> ::{remote_path}")
        subprocess.run(["mcopy", "-i", self.spec, "-o", local_path,
                        f"::{remote_path}"], check=True)

    def mkdir(self, remote_path):
        subprocess.run(["mmd", "-i", self.spec, f"::{remote_path}"],
                       check=False, capture_output=True)

    def remove(self, remote_path):
        subprocess.run(["mdel", "-i", self.spec, f"::{remote_path}"],
                       check=False, capture_output=True)

    def listing(self, remote_path="/"):
        return subprocess.run(["mdir", "-i", self.spec, f"::{remote_path}"],
                              capture_output=True, text=True).stdout


class HardwarePhysicalSDCardManager(SDCardManager):
    """A card mounted on this host. The bulk path."""

    def __init__(self, mount_path):
        self.mount_path = mount_path

    def push_file(self, local_path, remote_path):
        dest = os.path.join(self.mount_path, remote_path.lstrip("/"))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        print(f"[SD mount] {local_path} -> {dest}")
        shutil.copy(local_path, dest)

    def mkdir(self, remote_path):
        os.makedirs(os.path.join(self.mount_path, remote_path.lstrip("/")),
                    exist_ok=True)

    def remove(self, remote_path):
        try:
            os.remove(os.path.join(self.mount_path, remote_path.lstrip("/")))
        except FileNotFoundError:
            pass


class HardwareProbeSDCardManager(SDCardManager):
    """The device's own card, written over the debug probe. The sdpush path."""

    def __init__(self, gnw_instance):
        self.gnw = gnw_instance

    def push_file(self, local_path, remote_path):
        # gnwmanager rejects a relative path outright ("path shall start with
        # '/'"), while the image and mount managers want one relative to the
        # card root. compose() speaks the relative form, so anchor it here
        # rather than making every caller know which manager it holds.
        remote = remote_path if remote_path.startswith("/") else "/" + remote_path
        print(f"[SD probe] {local_path} -> {remote}")
        with open(local_path, "rb") as f:
            self.gnw.sd_write_file(remote, f.read())

    def mkdir(self, remote_path):
        # Nothing to do, and nothing we CAN do: the on-device helper writes,
        # reads, lists and deletes files but cannot create a directory, and a
        # write into a missing one fails with BAD_SD_OPEN. /roms/<sys> and
        # /data/... exist on any card retro-go has run on; /cores/dosat/ is
        # made by the core itself at its first launch (src/main.c).
        pass

    def remove(self, remote_path):
        remote = remote_path if remote_path.startswith("/") else "/" + remote_path
        # No delete in the gnwmanager API we use; truncating to zero bytes is
        # enough for /CONFIG, whose parser rejects a short file.
        self.gnw.sd_write_file(remote, b"")


def create_image(path, size_mb=128, label="RETROGO", script=None):
    """Create a partitioned, formatted SD image.

    Uses the firmware's own make_sdcard_image.py (vendored) for the MBR, then
    mformat inside the partition -- the same two steps its Makefile.common does.
    """
    script = script or os.path.join(os.path.dirname(__file__), "..",
                                    "make_sdcard_image.py")
    subprocess.run(["python3", script, path, "--size-mb", str(size_mb)],
                   check=True)
    target = f"{path}{MTOOLS_PARTITION_OFFSET}"
    if subprocess.run(["mformat", "-i", target, "-F", "-v", label, "::"]).returncode == 0:
        return path
    # Some mtools builds (seen: 4.0.17) refuse an image partition without its
    # geometry ("Unknown geometry"), then refuse FAT32 on a 127 MB partition
    # with the default cluster size ("Too few clusters"). Give both: the
    # partition runs from sector 2048 to the end of the image, one sector per
    # cluster. Only tried when the plain command fails, so a working mtools
    # formats exactly as before.
    sectors = os.path.getsize(path) // 512 - 2048
    subprocess.run(["mformat", "-i", target, "-T", str(sectors), "-h", "64",
                    "-s", "32", "-c", "1", "-F", "-v", label, "::"], check=True)
    return path


def push_tree(manager, local_dir):
    """Copy a directory tree onto the card, preserving layout."""
    local_dir = local_dir.rstrip("/")
    for root, dirs, files in os.walk(local_dir):
        rel = os.path.relpath(root, local_dir)
        remote_dir = "" if rel == "." else rel.replace(os.sep, "/")
        if remote_dir:
            manager.mkdir(remote_dir)
        for name in sorted(files):
            remote = f"{remote_dir}/{name}" if remote_dir else name
            manager.push_file(os.path.join(root, name), remote)


def module_files(core_bin, core_name="dosat"):
    """The loadable modules built with `core_bin` (x86_mod.h): the <NAME>.BIN
    files in the folder named like the core, beside it (make pack writes
    dosat/ next to dosat.bin). Empty if there is none."""
    d = os.path.join(os.path.dirname(os.path.abspath(core_bin)), core_name)
    if not os.path.isdir(d):
        return []
    return sorted(os.path.join(d, f) for f in os.listdir(d)
                  if f.upper().endswith(".BIN"))


def push_modules(manager, core_bin, core_name="dosat"):
    """-> /cores/<core_name>/. A module from another build is refused by the
    core (its build id), so the folder always travels with its core."""
    files = module_files(core_bin, core_name)
    if files:
        manager.mkdir(f"cores/{core_name}")
    for f in files:
        manager.push_file(f, f"cores/{core_name}/{os.path.basename(f)}")


# Where DosAT looks for a title's .cfg: X86_CFG_DIR in src/main.c.
CFG_DIR = "data/dos/dosat"


def compose(manager, core_bin=None, core_name="dosat", rom=None, rom_dir="dos",
            config=None, content_dir=None, sidecars=True):
    """Lay out everything the firmware needs, onto any destination.

    content_dir  the firmware's sd_content tree (fonts, lang, bios). Without
                 fonts the launcher renders empty frames and nothing else.
    core_bin     packed core -> /cores/<core_name>.bin (creates the system tab)
    rom          guest .dsk -> /roms/<rom_dir>/, with .dosmeta/.jpg sidecars;
                 its .cfg -> /data/dos/dosat/
    config       /CONFIG -- preselects the ROM and disables idle standby
    """
    if content_dir:
        push_tree(manager, content_dir)

    # cores/ and roms/ are build products in sd_content; a clean firmware build
    # removes them, so create rather than assume.
    for d in ("cores", "data", "data/dos", CFG_DIR, "roms", f"roms/{rom_dir}"):
        manager.mkdir(d)

    if core_bin:
        manager.push_file(core_bin, f"cores/{core_name}.bin")
        push_modules(manager, core_bin, core_name)

    # `rom` may be one path or many: a card for interactive use wants the whole
    # library, an automated capture wants exactly one title.
    roms = [] if not rom else ([rom] if isinstance(rom, str) else list(rom))
    for one in roms:
        base = os.path.splitext(one)[0]
        manager.push_file(one, f"roms/{rom_dir}/{os.path.basename(one)}")
        if sidecars:
            # .iso/.cue/.bin: a CD image the .cfg names (`[cd] image`).
            for ext in (".cfg", ".dosmeta", ".jpg", ".iso", ".cue", ".bin"):
                if os.path.exists(base + ext):
                    # the core reads a title's .cfg from /data/dos/dosat/
                    where = CFG_DIR if ext == ".cfg" else f"roms/{rom_dir}"
                    manager.push_file(base + ext,
                                      f"{where}/{os.path.basename(base)}{ext}")

    if config:
        manager.push_file(config, "CONFIG")
    else:
        # Populating an EXISTING card (--keep, or a card from a gwemu profile)
        # leaves any CONFIG already on it in place, so "no config" silently
        # keeps preselecting whatever the last run chose. Not writing one is
        # not the same as not having one.
        manager.remove("CONFIG")
