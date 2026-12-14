"""Type text into the core's emulated PC keyboard, through any target backend.

The console's buttons make only the keys a title's .dos/.cfg maps them to, and
a DOS installer asks for letters: Dark Forces' iMUSE setup wants R/P and S/N,
a game wants a name. The core's keyboard controller holds a 16-byte queue of
set-1 scancodes (x86_io.kbd_queue, x86_io.c:x86_kbd_scancode) that the guest
drains through IRQ 1 and port 60h; a host write into that queue IS a keypress
to the guest -- BIOS, INT 16h and a game's own IRQ 1 handler all see it.

Each key is HELD: its make codes (Shift and the E0 prefix included) go in,
`hold` seconds pass (0.3 by default), then its break codes. Games built on the Wolfenstein 3D
engine (Blake Stone) do not read a buffer: their menus poll a key-DOWN table
once a frame, and a make followed at once by its break is never seen down --
Esc did nothing there, and 0.1 s held still missed its Y/N prompt; 0.4 s worked.
Each half is written with the target HALTED (head/tail and the bytes in one
consistent step), and only whole, when the queue has room for all of it, so a
full queue makes the host wait instead of dropping codes.
The offsets come from the ELF's absolute IO_KBD_* symbols (offset.c), not from
this file.

Text: plain characters, upper case and shifted symbols get Shift; {NAME} is a
named key (ENTER ESC TAB BKSP SPACE F1-F12 UP DOWN LEFT RIGHT HOME END PGUP
PGDN INS DEL), {{ is a literal brace. "\\n" in the text is Enter.

Used by scripts/console_play.py `type` (silicon) and tests/test_keyboard_retrogo.py
(gwemu): the backend only needs halt/resume/read_memory/write_memory.
"""
import time

_ROW = {
    0x02: "1!", 0x03: "2@", 0x04: "3#", 0x05: "4$", 0x06: "5%", 0x07: "6^",
    0x08: "7&", 0x09: "8*", 0x0A: "9(", 0x0B: "0)", 0x0C: "-_", 0x0D: "=+",
    0x1A: "[{", 0x1B: "]}", 0x27: ";:", 0x28: "'\"", 0x29: "`~", 0x2B: "\\|",
    0x33: ",<", 0x34: ".>", 0x35: "/?",
}
CHARS = {}                      # char -> (scancode, shifted)
for _sc, _pair in _ROW.items():
    CHARS[_pair[0]] = (_sc, False)
    CHARS[_pair[1]] = (_sc, True)
for _base, _row in ((0x10, "qwertyuiop"), (0x1E, "asdfghjkl"), (0x2C, "zxcvbnm")):
    for _i, _c in enumerate(_row):
        CHARS[_c] = (_base + _i, False)
        CHARS[_c.upper()] = (_base + _i, True)
CHARS[" "] = (0x39, False)
CHARS["\n"] = (0x1C, False)
CHARS["\t"] = (0x0F, False)

NAMED = {                       # name -> (scancode, extended)
    "ENTER": (0x1C, False), "ESC": (0x01, False), "TAB": (0x0F, False),
    "BKSP": (0x0E, False), "SPACE": (0x39, False),
    "UP": (0x48, True), "DOWN": (0x50, True), "LEFT": (0x4B, True),
    "RIGHT": (0x4D, True), "HOME": (0x47, True), "END": (0x4F, True),
    "PGUP": (0x49, True), "PGDN": (0x51, True), "INS": (0x52, True),
    "DEL": (0x53, True),
}
for _n in range(1, 11):
    NAMED[f"F{_n}"] = (0x3A + _n, False)
NAMED["F11"] = (0x57, False)
NAMED["F12"] = (0x58, False)

LSHIFT = 0x2A
QUEUE = 16


def codes_for(text):
    """The text as a list of keys, each (make bytes, break bytes)."""
    keys, i = [], 0
    text = text.replace("\\n", "\n")
    while i < len(text):
        c = text[i]
        if c == "{" and text.startswith("{{", i):
            c, i = "{", i + 2
        elif c == "{":
            end = text.find("}", i)
            if end < 0:
                raise ValueError(f"unclosed {{ at {i} in {text!r}")
            name = text[i + 1:end].upper()
            if name not in NAMED:
                raise ValueError(f"unknown key {{{name}}}; known: "
                                 + " ".join(sorted(NAMED)))
            sc, ext = NAMED[name]
            keys.append(([0xE0, sc], [0xE0, sc | 0x80]) if ext
                        else ([sc], [sc | 0x80]))
            i = end + 1
            continue
        else:
            i += 1
        if c not in CHARS:
            raise ValueError(f"no key for {c!r}")
        sc, shift = CHARS[c]
        keys.append(([LSHIFT, sc], [sc | 0x80, LSHIFT | 0x80]) if shift
                    else ([sc], [sc | 0x80]))
    return keys


def _queue(backend, q, head, tail, codes, timeout):
    """Append `codes` to the guest's queue in one halted step, once it fits."""
    end = time.monotonic() + timeout
    while True:
        backend.halt()
        try:
            h, t = bytes(backend.read_memory(head, 2))   # head, tail adjacent
            if tail != head + 1:
                t = bytes(backend.read_memory(tail, 1))[0]
            if (h - t - 1) % QUEUE >= len(codes):
                for code in codes:
                    backend.write_memory(q + t, bytes([code]))
                    t = (t + 1) % QUEUE
                backend.write_memory(tail, bytes([t]))
                return
        finally:
            backend.resume()
        if time.monotonic() > end:
            raise TimeoutError("the guest is not draining the keyboard "
                               "queue (is the core running?)")
        time.sleep(0.05)


def type_text(backend, syms, text, gap=0.15, hold=0.3, timeout=10.0):
    """Press and release every key of `text` (held `hold` s); returns the count."""
    io = syms["x86_io"]
    q, head, tail = (io + syms["IO_KBD_QUEUE"], io + syms["IO_KBD_HEAD"],
                     io + syms["IO_KBD_TAIL"])
    keys = codes_for(text)
    for make, brk in keys:
        _queue(backend, q, head, tail, make, timeout)
        time.sleep(hold)
        _queue(backend, q, head, tail, brk, timeout)
        time.sleep(gap)
    return len(keys)
