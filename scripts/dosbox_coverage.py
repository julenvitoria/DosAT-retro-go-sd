#!/usr/bin/env python3
"""dosbox_coverage.py -- which DOS/BIOS service functions DOSBox-X answers that
this core does not.

The core answers DOS and BIOS calls itself (HLE), one subfunction at a time, so
the honest measure of how much of "DOS" it covers is a side-by-side list of the
case labels in each service's dispatch switch: ours (x86_*.c) against
DOSBox-X's (src/dos, src/ints). This prints, per service, the subfunctions
DOSBox-X has and we do not. It reads source only; nothing is built or run.

Each switch is found by the function that contains it and the expression it
switches on, not by line number, so the table survives edits on both sides.
Only the FIRST branch of every #if is kept (DOSBox-X's alternatives open the
same braces), and comments/strings/char literals are stripped in one pass so a
"/*" inside a string cannot open a comment.

    python3 scripts/dosbox_coverage.py --dbx build/run/dosbox-x-src/dbx

--dbx is a checkout of https://github.com/joncampbell123/dosbox-x (a sparse
one with src/dos and src/ints is enough). docs/auditoria-dosbox.md is the
annotated reading of this output.
"""
import argparse, os, re, sys

def strip(text):
    out = []; i = 0; n = len(text)
    while i < n:
        c = text[i]
        if text.startswith('//', i):
            while i < n and text[i] != '\n': i += 1
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2); i = n if j < 0 else j + 2; out.append(' ')
        elif c in '"\'':
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == '\\' else 1
            out.append('0'); i = j + 1
        else:
            out.append(c); i += 1
    return ''.join(out)

def first_branch(text):
    keep = []; stack = []
    for l in text.split('\n'):
        t = re.sub(r'^#\s+', '#', l.strip())
        if t.startswith('#if'): stack.append(True); continue
        if t.startswith('#el'):
            if stack: stack[-1] = False
            continue
        if t.startswith('#endif'):
            if stack: stack.pop()
            continue
        if all(stack): keep.append(l)
    return '\n'.join(keep)

def labels(path, func, switch, defs=None, nth=1):
    """Case labels at depth 1 of the nth `switch (<switch>)` after `func`."""
    raw = open(path, errors='replace').read()
    text = strip(first_branch(raw))
    m = re.search(func, text)
    if not m:
        sys.exit('%s: function %r not found' % (path, func))
    pat = re.compile(r'switch\s*\(\s*' + switch + r'\s*\)'); s = None; pos = m.end()
    for _ in range(nth):
        s = pat.search(text, pos)
        if not s: break
        pos = s.end()
    if not s:
        sys.exit('%s: switch (%s) not found after %r' % (path, switch, func))
    i = text.index('{', s.end()); depth = 0; out = set(); j = i
    while j < len(text):
        c = text[j]
        if c == '{': depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0: break
        elif depth == 1 and text.startswith('case', j) and not text[j-1].isalnum() \
                and not text[j+4].isalnum():
            k = text.index(':', j)
            while text[k+1] == ':': k = text.index(':', k + 2)
            lab = text[j+4:k].strip()
            r = re.match(r'(\w+)\s*\.\.\.\s*(\w+)$', lab)
            if r:
                out |= set(range(int(r.group(1), 0), int(r.group(2), 0) + 1))
            elif defs and lab in defs:
                out.add(defs[lab])
            else:
                try: out.add(int(lab.rstrip('uU'), 0))
                except ValueError: pass
        j += 1
    return out

# (service, DOSBox-X file, function, switch expr) vs (our file, function, switch expr)
TABLE = [
    ('INT 21h DOS', 'src/dos/dos.cpp', r'DOS_21Handler\s*\(', r'reg_ah',
     'x86_dos.c', r'static int dos_int21_raw\s*\(', r'func'),
    ('INT 21h AH=44h IOCTL', 'src/dos/dos_ioctl.cpp', r'bool DOS_IOCTL\s*\(\s*void', r'reg_al',
     'x86_dos.c', r'case 0x44:\s', r'\(uint8_t\)\(r\[0\] & 0xFF\)'),
    ('INT 10h video', 'src/ints/int10.cpp', r'INT10_Handler\s*\(', r'reg_ah',
     'x86_bios.c', r'int x86_bios_video\s*\(', r'func'),
    ('INT 16h teclado', 'src/ints/bios_keyboard.cpp', r'INT16_Handler\s*\(', r'reg_ah',
     'x86_bios.c', r'int x86_bios_keyboard\s*\(', r'func'),
    ('INT 15h sistema', 'src/ints/bios.cpp', r'Bitu INT15_Handler\s*\(\s*void\s*\)\s*\{', (r'reg_ah', 2),
     'x86_bios.c', r'int x86_bios_system\s*\(', r'func'),
    ('INT 1Ah reloj', 'src/ints/bios.cpp', r'Bitu INT1A_Handler\s*\(', r'reg_ah',
     'x86_bios.c', r'int x86_bios_time\s*\(', r'func'),
    ('INT 67h EMS', 'src/ints/ems.cpp', r'Bitu INT67_Handler\s*\(', r'reg_ah',
     'x86_ems.c', r'int x86_ems_int67\s*\(', r'func'),
    ('XMS', 'src/ints/xms.cpp', r'Bitu XMS_Handler\s*\(', r'reg_ah',
     'x86_xms.c', r'int x86_xms_control\s*\(', r'func'),
    ('INT 33h raton', 'src/ints/mouse.cpp', r'Bitu INT33_Handler\s*\(', r'reg_ax',
     'x86_mouse.c', r'int x86_mouse_int33\s*\(', r'AX'),
]

# Answered before the switch is reached: dos_int21_dispatch() owns 45h/46h.
OUTSIDE = {'INT 21h DOS': {0x45, 0x46},
           # x86_hle.c's mouse_handler_call() owns the handlers.
           'INT 33h raton': {0x0C, 0x14}}

# Answered by a loadable module (x86_mod.h). A module's key names a whole
# vector (X86_MOD_KEY(v, ANY, ANY)), so what it answers is read from its own
# dispatch, as the core's is: (file, function, switch expr) per service, or
# for an if-chain the `<var> == 0xNN` tests in the function.
MOD_TABLE = {
    'INT 21h DOS': [('mods/dos21.c', r'int dos21_entry\s*\(', r'func'),
                    ('mods/fcb.c', r'int fcb_entry\s*\(', r'func')],
    'INT 21h AH=44h IOCTL': [('mods/dos21.c', r'static int dos21_ioctl\s*\(', r'al')],
    'INT 10h video': [('mods/vbios.c', r'int vbios_entry\s*\(', None)],
    'INT 15h sistema': [('mods/sys15.c', r'int sys15_entry\s*\(', r'ah')],
    'INT 67h EMS': [('mods/ems40.c', r'int ems40_entry\s*\(', r'func')],
    'INT 33h raton': [('mods/mouse2.c', r'int mouse2_entry\s*\(', r'func')],
}

def if_labels(path, func):
    """`ah == 0xNN` tests from `func` to the end of its body."""
    text = strip(first_branch(open(path, errors='replace').read()))
    m = re.search(func, text)
    if not m:
        sys.exit('%s: function %r not found' % (path, func))
    i = text.index('{', m.end()); depth = 0; j = i
    while j < len(text):
        depth += {'{': 1, '}': -1}.get(text[j], 0)
        if depth == 0: break
        j += 1
    return {int(v, 0) for v in re.findall(r'\bah\s*==\s*(0x[0-9A-Fa-f]+)', text[i:j])}

def module_labels(root, name):
    out = set()
    for path, func, sw in MOD_TABLE.get(name, []):
        path = os.path.join(root, path)
        out |= labels(path, func, sw) if sw else if_labels(path, func)
    if name == 'INT 21h DOS':
        out.discard(0x44)       # IOCTL is counted on its own row
    return out

def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--dbx', required=True, help='DOSBox-X source checkout')
    a = ap.parse_args()
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
    for name, df, dfn, dsw, of, ofn, osw in TABLE:
        dpath = os.path.join(a.dbx, df)
        defs = {k: int(v, 16) for k, v in re.findall(
            r'#define\s+(\w+)\s+(0x[0-9a-fA-F]+)', open(dpath, errors='replace').read())}
        dsw, nth = dsw if isinstance(dsw, tuple) else (dsw, 1)
        d = labels(dpath, dfn, dsw, defs, nth)
        o = (labels(os.path.join(root, of), ofn, osw) | OUTSIDE.get(name, set())
             | module_labels(root, name))
        print('== %s: DOSBox-X %d, nosotros %d' % (name, len(d), len(o)))
        print('   faltan:', ' '.join('%02X' % x for x in sorted(d - o)) or '-')
        if o - d:
            print('   solo nuestras:', ' '.join('%02X' % x for x in sorted(o - d)))

if __name__ == '__main__':
    main()
