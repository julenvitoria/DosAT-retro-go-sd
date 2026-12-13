/* Values and the bytecode-14 interpreter.
 *
 * Encoding (checked on a real data.win with gmrunner/tools/disasm.py): one
 * 32-bit word per instruction, opcode in bits 31-24, operand types in bits
 * 19-16 (type1) and 23-20 (type2), a 16-bit value in bits 15-0. Push of a
 * double/int32/string/variable and every Pop and Call carry one more word
 * (two for a double). Stack order of the compound forms, from the game:
 *   x[i] = v      push v; push inst; push i; pop.v [array]
 *   x[i]          push inst; push i; push.v [array]
 *   e.x           push e; push.v [stacktop]
 *   f(a, b)       push b; push a; call f(argc=2)      (arg0 on top)
 *   with (t) {}   push t; pushenv ->popenv; body; popenv ->body
 */
#include "gm.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- values */

Value v_real(double r) { Value v; v.t = V_REAL; v.r = r; return v; }
Value v_undef(void) { Value v; v.t = V_UNDEF; v.r = 0; return v; }

Value v_strn(const char *s, int n)
{
    GmStr *g = malloc(sizeof(GmStr) + n + 1);
    g->rc = 1;
    g->len = n;
    memcpy(g->s, s, n);
    g->s[n] = 0;
    Value v; v.t = V_STR; v.s = g;
    return v;
}

Value v_str(const char *s) { return v_strn(s, (int)strlen(s)); }

void v_inc(Value v)
{
    if (v.t == V_STR) v.s->rc++;
    else if (v.t == V_ARR) v.a->rc++;
}

void v_dec(Value v)
{
    if (v.t == V_STR) {
        if (--v.s->rc == 0) free(v.s);
    } else if (v.t == V_ARR) {
        if (--v.a->rc == 0) {
            for (int r = 0; r < v.a->nrows; r++) {
                for (int c = 0; c < v.a->rows[r].n; c++) v_dec(v.a->rows[r].v[c]);
                free(v.a->rows[r].v);
            }
            free(v.a->rows);
            free(v.a);
        }
    }
}

double v_num(Value v)
{
    if (v.t == V_REAL) return v.r;
    if (v.t == V_STR) return atof(v.s->s);
    return 0;
}

const char *v_cstr(Value v) { return v.t == V_STR ? v.s->s : ""; }

bool v_truthy(Value v)
{
    if (v.t == V_REAL) return v.r > 0.5;
    if (v.t == V_STR) return v.s->len > 0;
    return false;
}

Value v_tostring(Value v)
{
    char b[64];
    if (v.t == V_STR) { v_inc(v); return v; }
    if (v.t != V_REAL) return v_str(v.t == V_UNDEF ? "undefined" : "");
    double r = v.r;
    if (r == floor(r) && fabs(r) < 1e15) snprintf(b, sizeof b, "%.0f", r);
    else snprintf(b, sizeof b, "%.2f", r);   /* GMS1 string(): 2 decimals */
    return v_str(b);
}

static Value *arr_slot(Value *var, int index, bool grow)
{
    if (var->t != V_ARR) {
        if (!grow) return NULL;
        v_dec(*var);
        GmArr *a = calloc(1, sizeof(GmArr));
        a->rc = 1;
        var->t = V_ARR;
        var->a = a;
    }
    GmArr *a = var->a;
    int row = index / 32000, col = index % 32000;
    if (index < 0) return NULL;
    if (row >= a->nrows) {
        if (!grow) return NULL;
        a->rows = realloc(a->rows, (row + 1) * sizeof(*a->rows));
        for (int r = a->nrows; r <= row; r++) { a->rows[r].n = 0; a->rows[r].v = NULL; }
        a->nrows = row + 1;
    }
    if (col >= a->rows[row].n) {
        if (!grow) return NULL;
        a->rows[row].v = realloc(a->rows[row].v, (col + 1) * sizeof(Value));
        for (int c = a->rows[row].n; c <= col; c++) a->rows[row].v[c] = v_real(0);
        a->rows[row].n = col + 1;
    }
    return &a->rows[row].v[col];
}

/* -------------------------------------------------------------- warnings */

void unimplemented(const char *what)
{
    static char seen[512][48];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (!strcmp(seen[i], what)) return;
    if (nseen < 512) snprintf(seen[nseen++], 48, "%s", what);
    fprintf(stderr, "gmrunner: not implemented: %s\n", what);
}

/* ------------------------------------------------------------ variables */

static int *var_builtin;            /* VARI index -> builtin id or -1 */

static void vars_init(void)
{
    if (var_builtin) return;
    Game *g = R->g;
    var_builtin = malloc(g->nvars * sizeof(int));
    for (int i = 0; i < g->nvars; i++)
        var_builtin[i] = builtin_var_id(g->var_names[i]);
}

typedef struct Frame {
    Inst *self, *other;
    int argc;
    Value *argv;
    Value *locals;
} Frame;

/* the instance a variable reference names: self, other, an object's first
   instance, or an instance id taken from the stack */
static Inst *resolve_inst(Frame *f, int it)
{
    if (it == -1) return f->self;
    if (it == -2) return f->other;
    if (it >= 100000) return inst_by_id(it);
    if (it >= 0) {
        for (int k = 0; k < R->ninst; k++) {
            Inst *i = R->inst[k];
            if (!i->dead && object_is(i->obj, it)) return i;
        }
    }
    return NULL;
}

static Value get_var(Frame *f, int var, int it, bool arr, int index)
{
    Game *g = R->g;
    const char *nm = g->var_names[var];
    if (it == -7) {                              /* local */
        Value *v = &f->locals[var];
        if (arr) { v = arr_slot(v, index, false); if (!v) return v_real(0); }
        v_inc(*v);
        return *v;
    }
    if (!strncmp(nm, "argument", 8)) {
        int k = -1;
        if (!nm[8]) k = arr ? index : 0;
        else if (!strcmp(nm + 8, "_count")) return v_real(f->argc);
        else k = atoi(nm + 8);
        if (k >= 0 && k < f->argc) { v_inc(f->argv[k]); return f->argv[k]; }
        return v_real(0);
    }
    if (it == -5) {                              /* global */
        if (var_builtin[var] >= 0) {
            bool h;
            Value v = builtin_get(f->self, var_builtin[var], arr ? index : 0, &h);
            if (h) return v;
        }
        Value *v = &R->globals[var];
        if (arr) { v = arr_slot(v, index, false); if (!v) return v_real(0); }
        v_inc(*v);
        return *v;
    }
    Inst *i = resolve_inst(f, it);
    if (var_builtin[var] >= 0) {
        bool h;
        Value v = builtin_get(i, var_builtin[var], arr ? index : 0, &h);
        if (h) return v;
    }
    if (!i) return v_real(0);
    Value *v = &i->vars[var];
    if (arr) { v = arr_slot(v, index, false); if (!v) return v_real(0); }
    v_inc(*v);
    return *v;
}

/* takes ownership of val */
static void set_var(Frame *f, int var, int it, bool arr, int index, Value val)
{
    Value *slot;
    if (it == -7) {
        slot = &f->locals[var];
    } else if (it == -5 && var_builtin[var] < 0) {
        slot = &R->globals[var];
    } else {
        Inst *i = it == -5 ? f->self : resolve_inst(f, it);
        if (var_builtin[var] >= 0 &&
            builtin_set(i, var_builtin[var], arr ? index : 0, val)) {
            v_dec(val);
            return;
        }
        if (it == -5) { slot = &R->globals[var]; }
        else {
            if (!i) { v_dec(val); return; }
            slot = &i->vars[var];
        }
    }
    if (arr) {
        slot = arr_slot(slot, index, true);
        if (!slot) { v_dec(val); return; }
    }
    v_dec(*slot);
    *slot = val;
}

/* ----------------------------------------------------------- interpreter */

#define STACK 2048

typedef struct Env {
    Inst *self, *other;
    Inst **list;
    int n, idx;
} Env;

static int cmp_vals(Value a, Value b, int *eq)
{
    if (a.t == V_STR && b.t == V_STR) {
        int c = strcmp(a.s->s, b.s->s);
        *eq = c == 0;
        return c;
    }
    double x = v_num(a), y = v_num(b);
    if (fabs(x - y) < 1e-5) { *eq = 1; return 0; }
    *eq = 0;
    return x < y ? -1 : 1;
}

static int64_t to_int(Value v) { return (int64_t)v_num(v); }

Value vm_run(int code, Inst *self, Inst *other, int argc, Value *argv)
{
    Game *g = R->g;
    vars_init();
    if (code < 0 || code >= g->ncodes) return v_real(0);
    const Code *c = &g->codes[code];
    const uint32_t *ins = c->ins;
    int n = c->nwords;

    Frame f = { self, other, argc, argv, NULL };
    f.locals = calloc(g->nvars, sizeof(Value));
    Value st[STACK];
    int sp = 0;
    Env env[32];
    int nenv = 0;
    Value ret = v_real(0);

#define PUSH(v) do { if (sp >= STACK) goto overflow; st[sp++] = (v); } while (0)
#define POP() (sp > 0 ? st[--sp] : v_real(0))

    int pc = 0;
    while (pc < n) {
        uint32_t w;
        memcpy(&w, &ins[pc], 4);
        int op = (int)(w >> 24);
        int t1 = (int)((w >> 16) & 0xF);
        int16_t low = (int16_t)(w & 0xFFFF);
        int32_t boff = (int32_t)(w << 8) >> 8;   /* branches: signed words */
        switch (op) {
        case 0x03: {                              /* conv t1 -> t2 */
            int t2 = (int)((w >> 20) & 0xF);
            if (sp > 0 && (t2 == 2 || t2 == 3) && st[sp - 1].t == V_REAL)
                st[sp - 1].r = (double)(int64_t)st[sp - 1].r;
            else if (sp > 0 && t2 == 4) {
                Value v = st[sp - 1];
                st[sp - 1] = v_real(v_truthy(v));
                v_dec(v);
            }
            (void)t1;
            pc++;
            break;
        }
        case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09:
        case 0x0A: case 0x0B: case 0x0C: case 0x0F: case 0x10: {
            Value b = POP(), a = POP(), r;
            if (op == 0x08 && a.t == V_STR && b.t == V_STR) {
                int la = a.s->len, lb = b.s->len;
                r = v_strn(a.s->s, la);
                GmStr *s = realloc(r.s, sizeof(GmStr) + la + lb + 1);
                memcpy(s->s + la, b.s->s, lb + 1);
                s->len = la + lb;
                r.s = s;
            } else {
                double x = v_num(a), y = v_num(b);
                switch (op) {
                case 0x04: r = v_real(x * y); break;
                case 0x05: r = v_real(y != 0 ? x / y : 0); break;
                case 0x06: r = v_real(y != 0 ? trunc(x / y) : 0); break;
                case 0x07: r = v_real(y != 0 ? fmod(x, y) : 0); break;
                case 0x08: r = v_real(x + y); break;
                case 0x09: r = v_real(x - y); break;
                case 0x0A: r = v_real((double)(to_int(a) & to_int(b))); break;
                case 0x0B: r = v_real((double)(to_int(a) | to_int(b))); break;
                case 0x0C: r = v_real((double)(to_int(a) ^ to_int(b))); break;
                case 0x0F: r = v_real((double)(to_int(a) << to_int(b))); break;
                default:   r = v_real((double)(to_int(a) >> to_int(b))); break;
                }
            }
            v_dec(a); v_dec(b);
            PUSH(r);
            pc++;
            break;
        }
        case 0x0D: {                              /* neg */
            Value a = POP();
            PUSH(v_real(-v_num(a)));
            v_dec(a);
            pc++;
            break;
        }
        case 0x0E: {                              /* not: logical on bool */
            Value a = POP();
            if (t1 == 4) PUSH(v_real(!v_truthy(a)));
            else PUSH(v_real((double)(~to_int(a))));
            v_dec(a);
            pc++;
            break;
        }
        case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: {
            Value b = POP(), a = POP();
            int eq, c2 = cmp_vals(a, b, &eq);
            bool r;
            switch (op) {
            case 0x11: r = !eq && c2 < 0; break;
            case 0x12: r = eq || c2 < 0; break;
            case 0x13: r = eq; break;
            case 0x14: r = !eq; break;
            case 0x15: r = eq || c2 > 0; break;
            default:   r = !eq && c2 > 0; break;
            }
            v_dec(a); v_dec(b);
            PUSH(v_real(r));
            pc++;
            break;
        }
        case 0x41: {                              /* pop.v */
            int ref = game_ref(g, &ins[pc]);
            uint32_t opw; memcpy(&opw, &ins[pc + 1], 4);
            int kind = (int)(opw >> 24);
            int it = low, index = 0;
            bool arr = false;
            if (kind == 0x00) {
                index = (int)to_int(st[sp - 1]); v_dec(POP());
                Value iv = POP(); it = (int)to_int(iv); v_dec(iv);
                arr = true;
            } else if (kind == 0x80) {
                Value iv = POP(); it = (int)to_int(iv); v_dec(iv);
            }
            Value val = POP();
            if (ref >= 0) set_var(&f, ref, it, arr, index, val);
            else v_dec(val);
            pc += 2;
            break;
        }
        case 0x82: {                              /* dup */
            int k = (w & 0xFF) + 1;
            for (int j = 0; j < k; j++) {
                Value v = st[sp - k + j];
                v_inc(v);
                PUSH(v);
            }
            pc++;
            break;
        }
        case 0x9D: ret = POP(); goto done;        /* ret */
        case 0x9E: goto done;                     /* exit */
        case 0x9F: v_dec(POP()); pc++; break;     /* popz */
        case 0xB7: pc += boff; break;
        case 0xB8: case 0xB9: {
            Value v = POP();
            bool t = v_truthy(v);
            v_dec(v);
            if ((op == 0xB8) == t) pc += boff; else pc++;
            break;
        }
        case 0xBB: {                              /* pushenv */
            Value tv = POP();
            int target = (int)to_int(tv);
            v_dec(tv);
            if (nenv >= 32) { fprintf(stderr, "with nested too deep\n"); goto done; }
            Env *e = &env[nenv++];
            e->self = f.self; e->other = f.other;
            Inst **lst = NULL;
            e->n = target_list(target, f.self, f.other, &lst);
            e->list = lst;
            e->idx = 0;
            if (e->n == 0) { pc += boff; break; }
            f.other = e->self;
            f.self = lst[0];
            pc++;
            break;
        }
        case 0xBC: {                              /* popenv */
            if (nenv == 0) { pc++; break; }
            Env *e = &env[nenv - 1];
            e->idx++;
            while (e->idx < e->n && e->list[e->idx]->dead) e->idx++;
            if (e->idx < e->n) {
                f.self = e->list[e->idx];
                pc += boff;
            } else {
                f.self = e->self; f.other = e->other;
                free(e->list);
                nenv--;
                pc++;
            }
            break;
        }
        case 0xC0: {                              /* push */
            switch (t1) {
            case 0: { double d; memcpy(&d, &ins[pc + 1], 8); PUSH(v_real(d)); pc += 3; break; }
            case 1: { float fl; memcpy(&fl, &ins[pc + 1], 4); PUSH(v_real(fl)); pc += 2; break; }
            case 2: case 4: { int32_t v; memcpy(&v, &ins[pc + 1], 4); PUSH(v_real(v)); pc += 2; break; }
            case 3: { int64_t v; memcpy(&v, &ins[pc + 1], 8); PUSH(v_real((double)v)); pc += 3; break; }
            case 6: {
                uint32_t si; memcpy(&si, &ins[pc + 1], 4);
                PUSH(si < (uint32_t)g->nstrings ? v_str(g->strings[si]) : v_str(""));
                pc += 2;
                break;
            }
            case 0xF: PUSH(v_real(low)); pc++; break;
            case 5: {
                int ref = game_ref(g, &ins[pc]);
                uint32_t opw; memcpy(&opw, &ins[pc + 1], 4);
                int kind = (int)(opw >> 24);
                int it = low, index = 0;
                bool arr = false;
                if (kind == 0x00) {
                    Value ix = POP(); index = (int)to_int(ix); v_dec(ix);
                    Value iv = POP(); it = (int)to_int(iv); v_dec(iv);
                    arr = true;
                } else if (kind == 0x80) {
                    Value iv = POP(); it = (int)to_int(iv); v_dec(iv);
                }
                PUSH(ref >= 0 ? get_var(&f, ref, it, arr, index) : v_real(0));
                pc += 2;
                break;
            }
            default:
                fprintf(stderr, "push of type %d in %s\n", t1, c->name);
                goto done;
            }
            break;
        }
        case 0xDA: {                              /* call */
            int ref = game_ref(g, &ins[pc]);
            int argn = (uint16_t)low;
            Value args[16];
            for (int k = 0; k < argn; k++) {
                Value a = POP();
                if (k < 16) args[k] = a; else v_dec(a);
            }
            if (argn > 16) argn = 16;
            Value r = v_real(0);
            if (ref >= 0) {
                const char *fn = g->func_names[ref & 0x3FFFFFFF];
                BuiltinFn b = builtin_fn(fn);
                if (b) r = b(f.self, f.other, argn, args);
                else unimplemented(fn);
            }
            for (int k = 0; k < argn; k++) v_dec(args[k]);
            PUSH(r);
            pc += 2;
            break;
        }
        case 0xFF: pc++; break;                   /* break: debugger trap */
        default:
            fprintf(stderr, "opcode %02x in %s at %d\n", op, c->name, pc);
            goto done;
        }
    }
    goto done;
overflow:
    fprintf(stderr, "stack overflow in %s\n", c->name);
done:
    while (sp > 0) v_dec(st[--sp]);
    while (nenv > 0) free(env[--nenv].list);
    for (int k = 0; k < g->nvars; k++) v_dec(f.locals[k]);
    free(f.locals);
    return ret;
}
