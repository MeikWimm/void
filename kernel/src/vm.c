#include "vm.h"
#include "console.h"
#include "cpu.h"
#include "heap.h"
#include "chan.h"
#include "event.h"
#include "input.h"
#include "keyboard.h"
#include "kprintf.h"
#include "kstring.h"
#include "revoke.h"
#include "blk.h"
#include "disk.h"
#include "ckpt.h"
#include "hlist.h"
#include "bank.h"
#include "nic.h"
#include "gfx.h"
#include "term.h"
#include "mouse.h"
#include "serial.h"
#include "timer.h"
#include "trace.h"

/* ===== Opcodes (docs/vbc.md) ============================================== */

enum {
    OP_UNREACHABLE = 0x00, OP_NOP = 0x01, OP_DROP = 0x02, OP_DUP = 0x03, OP_SWAP = 0x04, OP_TRAP = 0x05,
    OP_CONST = 0x10,
    OP_LGET = 0x20, OP_LSET = 0x21, OP_LTEE = 0x22,
    OP_ADD = 0x30, OP_SUB, OP_MUL, OP_DIVS, OP_REMS, OP_DIVU, OP_REMU, OP_AND, OP_OR, OP_XOR,
    OP_SHL, OP_SHRS, OP_SHRU,
    OP_EQ = 0x40, OP_NE, OP_LTS, OP_GTS, OP_LES, OP_GES, OP_LTU, OP_GTU, OP_EQZ,
    OP_LOAD8 = 0x50, OP_LOAD64, OP_STORE8, OP_STORE64, OP_MEMSIZE,
    OP_BLOCK = 0x60, OP_LOOP, OP_IF, OP_ELSE, OP_END, OP_BR, OP_BRIF, OP_RETURN, OP_CALL,
    OP_CAPGET = 0x70, OP_CAPCALL = 0x71, OP_CAPRESTRICT = 0x72, OP_CAPDROP = 0x73, OP_CAPRIGHTS = 0x74,
    OP_CAPTYPE = 0x75, OP_CAPCALLH = 0x76, OP_SPAWN = 0x77, OP_CHANNEW = 0x78, OP_CHANSEND = 0x79,
    OP_CAPNONE = 0x7A, OP_ERRTEXT = 0x7B, OP_EVBIND = 0x7C, OP_CAPAT = 0x7D, OP_CAPSLOT = 0x80,
    OP_CAPREVOKER = 0x81, OP_CAPWRAP = 0x82, OP_LISTNEW = 0x83, OP_LISTPUT = 0x84,
    OP_MEMGROW = 0x85, OP_SPAWNB = 0x86, OP_CHANTRY = 0x87, OP_CHANOWNS = 0x88,
    OP_GFXNEW = 0x89, OP_GFXDRAW = 0x8A,
};

volatile bool vm_preempt;
const char VM_WOULD_BLOCK[] = "(wartet)";

const char *vm_op_name(uint8_t op) {
    static const char *const n1[] = { "unreachable", "nop", "drop", "dup", "swap", "trap" };
    static const char *const n3[] = { "add", "sub", "mul", "div_s", "rem_s", "div_u", "rem_u", "and", "or",
                                      "xor", "shl", "shr_s", "shr_u" };
    static const char *const n4[] = { "eq", "ne", "lt_s", "gt_s", "le_s", "ge_s", "lt_u", "gt_u", "eqz" };
    static const char *const n5[] = { "load8_u", "load64", "store8", "store64", "mem.size" };
    static const char *const n6[] = { "block", "loop", "if", "else", "end", "br", "br_if", "return", "call" };
    if (op <= 0x05)               return n1[op];
    if (op == OP_CONST)           return "i64.const";
    if (op >= 0x20 && op <= 0x22) return op == 0x20 ? "local.get" : op == 0x21 ? "local.set" : "local.tee";
    if (op >= 0x30 && op <= 0x3C) return n3[op - 0x30];
    if (op >= 0x40 && op <= 0x48) return n4[op - 0x40];
    if (op >= 0x50 && op <= 0x54) return n5[op - 0x50];
    if (op >= 0x60 && op <= 0x68) return n6[op - 0x60];
    if (op == OP_CAPGET)          return "cap.get";
    if (op == OP_CAPCALL)         return "cap.call";
    if (op == OP_CAPRESTRICT)     return "cap.restrict";
    if (op == OP_CAPDROP)         return "cap.drop";
    if (op == OP_CAPRIGHTS)       return "cap.rights";
    if (op == OP_CAPTYPE)         return "cap.type";
    if (op == OP_CAPCALLH)        return "cap.callh";
    if (op == OP_SPAWN)           return "task.spawn";
    if (op == OP_CHANNEW)         return "chan.new";
    if (op == OP_CHANSEND)        return "chan.send";
    if (op == OP_CAPNONE)         return "cap.none";
    if (op == OP_ERRTEXT)         return "err.text";
    if (op == OP_EVBIND)          return "ev.bind";
    if (op == OP_CAPAT)           return "cap.at";
    if (op == OP_CAPSLOT)         return "cap.slot";
    if (op == OP_CAPREVOKER)      return "cap.revoker";
    if (op == OP_CAPWRAP)         return "cap.wrap";
    if (op == OP_LISTNEW)         return "list.new";
    if (op == OP_LISTPUT)         return "list.put";
    if (op == OP_MEMGROW)         return "mem.grow";
    if (op == OP_SPAWNB)          return "task.spawnb";
    if (op == OP_CHANTRY)         return "chan.trysend";
    if (op == OP_CHANOWNS)        return "chan.owns";
    if (op == OP_GFXNEW)          return "gfx.new";
    if (op == OP_GFXDRAW)         return "gfx.draw";
    return NULL;
}

/* Länge der Immediates je Opcode; -1 = unbekannter Opcode */
static int imm_len(uint8_t op) {
    switch (op) {
    case OP_CONST:                                  return 8;
    case OP_LGET: case OP_LSET: case OP_LTEE:       return 1;
    case OP_LOAD8: case OP_LOAD64: case OP_STORE8: case OP_STORE64: return 4;
    case OP_BLOCK: case OP_LOOP: case OP_IF:        return 1;
    case OP_BR: case OP_BRIF:                       return 1;
    case OP_CALL:                                   return 2;
    case OP_CAPGET:                                 return 1;
    case OP_TRAP:                                   return 1;
    case OP_CAPCALL: case OP_CAPCALLH:              return 2;
    case OP_SPAWN: case OP_CHANSEND: case OP_SPAWNB: case OP_CHANTRY: return 1;
    default:                                        return vm_op_name(op) ? 0 : -1;
    }
}

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

uint32_t vm_disasm(const struct vm_module *m, const uint8_t *code, uint32_t len, uint32_t pc, char *buf, size_t size) {
    uint8_t op = code[pc];
    const char *name = vm_op_name(op);
    int il = imm_len(op);
    if (name == NULL || pc + 1 + (uint32_t)il > len) {
        ksnprintf(buf, size, ".byte %#x", op);
        return 1;
    }
    const uint8_t *im = code + pc + 1;
    switch (op) {
    case OP_CONST:   ksnprintf(buf, size, "%s %ld", name, (int64_t)rd64(im)); break;
    case OP_LGET: case OP_LSET: case OP_LTEE: case OP_BR: case OP_BRIF: case OP_CAPGET: case OP_TRAP:
                     ksnprintf(buf, size, "%s %u", name, im[0]); break;
    case OP_LOAD8: case OP_LOAD64: case OP_STORE8: case OP_STORE64:
                     ksnprintf(buf, size, rd32(im) ? "%s +%u" : "%s", name, rd32(im)); break;
    case OP_BLOCK: case OP_LOOP: case OP_IF:
                     ksnprintf(buf, size, "%s%s", name, im[0] == VM_TYPE_I ? " -> i" : im[0] == VM_TYPE_H ? " -> h" : ""); break;
    case OP_CALL: {
        uint16_t f = rd16(im);
        ksnprintf(buf, size, "%s %s", name, m && f < m->nfuncs ? m->funcs[f].name : "?");
        break;
    }
    case OP_CAPCALL: case OP_CAPCALLH: ksnprintf(buf, size, "%s op=%u n=%u", name, im[0], im[1]); break;
    case OP_SPAWN: case OP_CHANSEND: case OP_SPAWNB: case OP_CHANTRY: ksnprintf(buf, size, "%s %u", name, im[0]); break;
    default:         ksnprintf(buf, size, "%s", name); break;
    }
    return 1 + (uint32_t)il;
}

/* ===== Laden ================================================================ */

struct reader {
    const uint8_t *p;
    size_t         len, pos;
    bool           ok;
};

static const uint8_t *take(struct reader *r, size_t n) {
    if (!r->ok || n > r->len - r->pos) {
        r->ok = false;
        return NULL;
    }
    const uint8_t *p = r->p + r->pos;
    r->pos += n;
    return p;
}
static uint8_t  get8(struct reader *r)  { const uint8_t *p = take(r, 1); return p ? p[0] : 0; }
static uint16_t get16(struct reader *r) { const uint8_t *p = take(r, 2); return p ? rd16(p) : 0; }
static uint32_t get32(struct reader *r) { const uint8_t *p = take(r, 4); return p ? rd32(p) : 0; }

#define FAIL(...) do { ksnprintf(err, errlen, __VA_ARGS__); goto fail; } while (0)

/* ===== Verifier =============================================================
 *
 * Läuft einmal linear durch den Code und führt dabei Buch über die TYPEN auf
 * dem Stapel (nicht über Werte). Für jeden offenen Block merkt er sich
 * Art, Ergebnistyp und Stapelhöhe beim Eintritt.
 *
 * Nebenbei entsteht die Sprungtabelle `target` für den Interpreter:
 *   bei block/if:  Position des zugehörigen end (if: des else, falls es eins gibt)
 *   bei else:      Position des zugehörigen end
 * So muss der Interpreter zur Laufzeit nie nach einem Blockende suchen.
 */

#define VSTACK 1024
#define VCTL   256

struct vblock {
    uint8_t  kind, type;
    uint32_t height;
    uint32_t start;         // Position des block/loop/if-Opcodes (FUNC: 0)
    bool     has_else;
};

#define KIND_FUNC 0xFF

struct vscratch {
    uint8_t       st[VSTACK];       // Typen auf dem Stapel
    struct vblock ctl[VCTL];
};

static bool verify_func(struct vm_module *m, struct vm_func *f, struct vscratch *vs, char *err, size_t errlen) {
    // Arbeitsspeicher pro Prüflauf (nicht static): zwei gleichzeitige Prüfungen — später
    // mit Scheduler oder mehreren CPUs — dürfen sich nie gegenseitig die Typen überschreiben.
    uint8_t *st = vs->st;
    struct vblock *ctl = vs->ctl;
    uint32_t h = 0, nctl = 0, max_h = 0, max_ctl = 0;
    bool unreachable = false;
    uint32_t nloc = (uint32_t)f->nparams + f->nlocals;

    ctl[nctl++] = (struct vblock){ .kind = KIND_FUNC, .type = f->nresults ? f->result_type : VM_TYPE_NONE };

#define VERR(...) do { char _m[96]; ksnprintf(_m, sizeof _m, __VA_ARGS__); \
                       ksnprintf(err, errlen, "%s, Byte %u (%s): %s", f->name, pc, \
                                 vm_op_name(op) ? vm_op_name(op) : "?", _m); return false; } while (0)
#define POP(t) do { if (h <= ctl[nctl - 1].height) VERR("Stapel leer (braucht %s)", (t) == VM_TYPE_H ? "Handle" : "Zahl"); \
                    if (st[h - 1] != (t)) VERR("erwartet %s, liegt %s", (t) == VM_TYPE_H ? "Handle" : "Zahl", \
                                               st[h - 1] == VM_TYPE_H ? "Handle" : "Zahl"); h--; } while (0)
#define PUSH(t) do { if (h >= VSTACK) VERR("Stapel zu tief"); st[h++] = (t); if (h > max_h) max_h = h; } while (0)

    uint32_t pc = 0;
    uint8_t op = 0;
    while (pc < f->code_len) {
        op = f->code[pc];
        int il = imm_len(op);
        if (il < 0) {
            VERR("unbekannter Opcode %#x", op);
        }
        if (pc + 1 + (uint32_t)il > f->code_len) {
            VERR("Anweisung ragt über das Codeende");
        }
        if (unreachable && op != OP_END && op != OP_ELSE) {
            VERR("toter Code nach br/return/unreachable (nur end oder else erlaubt)");
        }
        const uint8_t *im = f->code + pc + 1;
        m->ninstr++;

        switch (op) {
        case OP_UNREACHABLE: case OP_TRAP: unreachable = true; break;
        case OP_NOP: break;
        case OP_DROP:
            if (h <= ctl[nctl - 1].height) VERR("Stapel leer");
            h--;
            break;
        case OP_DUP: {
            if (h <= ctl[nctl - 1].height) VERR("Stapel leer");
            uint8_t t = st[h - 1];
            PUSH(t);
            break;
        }
        case OP_SWAP: {
            if (h < ctl[nctl - 1].height + 2) VERR("braucht zwei Werte");
            uint8_t t = st[h - 1]; st[h - 1] = st[h - 2]; st[h - 2] = t;
            break;
        }
        case OP_CONST: PUSH(VM_TYPE_I); break;
        case OP_LGET: case OP_LSET: case OP_LTEE: {
            if (im[0] >= nloc) VERR("Local %u gibt es nicht (nur %u)", im[0], nloc);
            uint8_t t = f->types[im[0]];
            if (op == OP_LGET) {
                PUSH(t);
            } else {
                POP(t);
                if (op == OP_LTEE) PUSH(t);
            }
            break;
        }
        case OP_EQZ: POP(VM_TYPE_I); PUSH(VM_TYPE_I); break;
        case OP_LOAD8: case OP_LOAD64: POP(VM_TYPE_I); PUSH(VM_TYPE_I); break;
        case OP_STORE8: case OP_STORE64: POP(VM_TYPE_I); POP(VM_TYPE_I); break;
        case OP_MEMSIZE: PUSH(VM_TYPE_I); break;
        case OP_BLOCK: case OP_LOOP: case OP_IF: {
            uint8_t bt = im[0];
            if (bt != VM_TYPE_NONE && bt != VM_TYPE_I && bt != VM_TYPE_H) VERR("ungültiger Blocktyp %#x", bt);
            if (op == OP_IF) POP(VM_TYPE_I);
            if (nctl >= VCTL) VERR("zu tief verschachtelt");
            ctl[nctl++] = (struct vblock){ .kind = op, .type = bt, .height = h, .start = pc };
            if (nctl > max_ctl) max_ctl = nctl;
            break;
        }
        case OP_ELSE: {
            struct vblock *b = &ctl[nctl - 1];
            if (b->kind != OP_IF || b->has_else) VERR("else ohne passendes if");
            if (!unreachable) {
                if (b->type != VM_TYPE_NONE) POP(b->type);
                if (h != b->height) VERR("if-Zweig hinterlässt %u Werte zu viel", h - b->height);
            }
            h = b->height;
            unreachable = false;
            b->has_else = true;
            f->target[b->start] = pc;   // if springt bei "falsch" hierher
            b->start = pc;              // end trägt sich gleich beim else ein
            break;
        }
        case OP_END: {
            struct vblock *b = &ctl[nctl - 1];
            if (!unreachable) {
                if (b->type != VM_TYPE_NONE) POP(b->type);
                if (h != b->height) VERR("Block hinterlässt %u Werte zu viel", h - b->height);
            }
            if (b->kind == OP_IF && b->type != VM_TYPE_NONE && !b->has_else) VERR("if mit Ergebnis braucht else");
            h = b->height;
            unreachable = false;
            if (b->kind == KIND_FUNC) {
                if (pc + 1 != f->code_len) VERR("Code nach dem Ende der Funktion");
                nctl--;
                break;
            }
            f->target[b->start] = pc;
            nctl--;
            if (b->type != VM_TYPE_NONE) PUSH(b->type);
            break;
        }
        case OP_BR: case OP_BRIF: {
            if (op == OP_BRIF) POP(VM_TYPE_I);
            if (im[0] >= nctl) VERR("Sprungtiefe %u, aber nur %u Blöcke offen", im[0], nctl);
            struct vblock *b = &ctl[nctl - 1 - im[0]];
            uint8_t lt = b->kind == OP_LOOP ? VM_TYPE_NONE : b->type;   // loop: Sprung an den Anfang, ohne Wert
            if (lt != VM_TYPE_NONE) {
                if (h <= ctl[nctl - 1].height || st[h - 1] != lt) VERR("Sprung braucht das Blockergebnis auf dem Stapel");
            }
            if (op == OP_BR) unreachable = true;
            break;
        }
        case OP_RETURN:
            if (f->nresults) {
                if (h <= ctl[nctl - 1].height || st[h - 1] != f->result_type) VERR("return ohne passendes Ergebnis");
            }
            unreachable = true;
            break;
        case OP_CALL: {
            uint16_t ci = rd16(im);
            if (ci >= m->nfuncs) VERR("Funktion %u gibt es nicht", ci);
            struct vm_func *c = &m->funcs[ci];
            for (int i = c->nparams - 1; i >= 0; i--) POP(c->types[i]);
            if (c->nresults) PUSH(c->result_type);
            break;
        }
        case OP_CAPGET:
            if (im[0] >= CAP_SLOTS) VERR("cap.get: so viele Handle-Plätze gibt es nicht");
            PUSH(VM_TYPE_H);
            break;
        case OP_CAPRESTRICT: POP(VM_TYPE_I); POP(VM_TYPE_H); PUSH(VM_TYPE_H); break;   // [h, Maske] -> [h']
        case OP_CAPDROP: POP(VM_TYPE_H); break;
        case OP_CAPRIGHTS: case OP_CAPTYPE: POP(VM_TYPE_H); PUSH(VM_TYPE_I); break;
        case OP_CAPCALL: case OP_CAPCALLH: {
            if (im[1] > 8) VERR("höchstens 8 Argumente");
            for (int i = 0; i < im[1]; i++) POP(VM_TYPE_I);
            POP(VM_TYPE_H);   // <- hier scheitert jeder Versuch, ein Handle aus einer Zahl zu machen
            PUSH(op == OP_CAPCALL ? VM_TYPE_I : VM_TYPE_H);     // callh liefert ein (neues) Handle
            break;
        }
        case OP_SPAWN: {      // [Programm, h1 .. hn] -> [Task]
            if (im[0] > 8) VERR("höchstens 8 Handles für den neuen Task");
            for (int i = 0; i < im[0]; i++) POP(VM_TYPE_H);
            POP(VM_TYPE_H);
            PUSH(VM_TYPE_H);
            break;
        }
        case OP_SPAWNB: {     // [Bank, Programm, h1 .. hn] -> [Task]
            if (im[0] > 8) VERR("höchstens 8 Handles für den neuen Task");
            for (int i = 0; i < im[0]; i++) POP(VM_TYPE_H);
            POP(VM_TYPE_H);
            POP(VM_TYPE_H);
            PUSH(VM_TYPE_H);
            break;
        }
        case OP_MEMGROW: POP(VM_TYPE_I); PUSH(VM_TYPE_I); break;                       // [Seiten] -> [alte Seiten | -1]
        case OP_CHANNEW: PUSH(VM_TYPE_H); break;
        case OP_CAPNONE: PUSH(VM_TYPE_H); break;                                        // [] -> [leeres Handle]
        case OP_ERRTEXT: POP(VM_TYPE_I); POP(VM_TYPE_I); PUSH(VM_TYPE_I); break;      // [Adresse, max] -> [Länge]
        case OP_EVBIND: POP(VM_TYPE_I); POP(VM_TYPE_H); POP(VM_TYPE_H); break;        // [Quelle, Sendeende, Marke] -> []
        case OP_CAPAT: POP(VM_TYPE_I); PUSH(VM_TYPE_H); break;                         // [Platz] -> [h]
        case OP_CAPSLOT: POP(VM_TYPE_H); PUSH(VM_TYPE_I); break;                       // [h] -> [Platz]
        case OP_CAPREVOKER: PUSH(VM_TYPE_H); break;                                      // [] -> [Widerrufer]
        case OP_CAPWRAP: POP(VM_TYPE_H); POP(VM_TYPE_H); PUSH(VM_TYPE_H); break;       // [h, Widerrufer] -> [h']
        case OP_LISTNEW: POP(VM_TYPE_I); PUSH(VM_TYPE_H); break;                         // [n] -> [Liste]
        case OP_CHANOWNS: POP(VM_TYPE_H); POP(VM_TYPE_H); PUSH(VM_TYPE_I); break;       // [h, Empfangsende] -> [0|1]
        case OP_GFXNEW: POP(VM_TYPE_I); POP(VM_TYPE_I); PUSH(VM_TYPE_H); break;          // [b, h] -> [Leinwand]
        case OP_GFXDRAW:      // [Bildschirm, Leinwand, x, y, sx, sy, b, h] -> []
            for (int i = 0; i < 6; i++) POP(VM_TYPE_I);
            POP(VM_TYPE_H);
            POP(VM_TYPE_H);
            break;
        case OP_LISTPUT: POP(VM_TYPE_H); POP(VM_TYPE_I); POP(VM_TYPE_H); break;        // [Liste, i, h] -> []
        case OP_CHANSEND:     // [Sendeende, Adresse, Länge, h1 .. hn] -> [0 gesendet | -1 niemand empfängt]
        case OP_CHANTRY: {    // Etappe 18: dasselbe, wartet aber nie (-2 = Schlange voll)
            if (im[0] > 4) VERR("höchstens 4 Handles pro Nachricht");
            for (int i = 0; i < im[0]; i++) POP(VM_TYPE_H);
            POP(VM_TYPE_I);
            POP(VM_TYPE_I);
            POP(VM_TYPE_H);
            PUSH(VM_TYPE_I);
            break;
        }
        default:
            if (op >= OP_ADD && op <= OP_GTU) {     // alle zweistelligen Zahlenoperationen
                POP(VM_TYPE_I); POP(VM_TYPE_I); PUSH(VM_TYPE_I);
                break;
            }
            VERR("unbekannter Opcode");
        }
        pc += 1 + (uint32_t)il;
        if (nctl == 0) {
            break;
        }
    }
    if (nctl != 0) {
        ksnprintf(err, errlen, "%s: Funktion endet nicht mit end", f->name);
        return false;
    }
    f->max_stack = (uint16_t)max_h;
    f->max_ctl = (uint16_t)max_ctl;
    return true;
#undef VERR
#undef POP
#undef PUSH
}

struct vm_module *vm_load(const char *name, const uint8_t *bytes, size_t len, char *err, size_t errlen) {
    struct vm_module *m = kzalloc(sizeof *m);
    if (m == NULL) {
        ksnprintf(err, errlen, "kein Speicher");
        return NULL;
    }
    size_t nl = strlen(name) < sizeof m->name - 1 ? strlen(name) : sizeof m->name - 1;
    memcpy(m->name, name, nl);
    m->image = kmalloc(len ? len : 1);
    if (m->image == NULL) FAIL("kein Speicher für %lu Byte", (uint64_t)len);
    memcpy(m->image, bytes, len);
    m->image_len = len;

    struct reader r = { .p = m->image, .len = len, .ok = true };
    const uint8_t *magic = take(&r, 4);
    if (!magic || memcmp(magic, "VOID", 4) != 0) FAIL("keine void-Datei (Magie fehlt)");
    if (get16(&r) != 1) FAIL("unbekannte Version");
    m->nfuncs = get16(&r);
    m->mem_size = get32(&r);
    m->entry = get16(&r);
    m->ndata = get16(&r);
    if (!r.ok) FAIL("Kopf abgeschnitten");
    if (m->nfuncs == 0 || m->nfuncs > VM_MAX_FUNCS) FAIL("%u Funktionen (erlaubt 1–%d)", m->nfuncs, VM_MAX_FUNCS);
    if (m->mem_size > VM_MAX_MEMORY) FAIL("Speicher %u Byte (erlaubt bis %u)", m->mem_size, VM_MAX_MEMORY);
    if (m->entry >= m->nfuncs) FAIL("Startfunktion %u gibt es nicht", m->entry);

    if ((uint64_t)m->ndata * 8 > r.len - r.pos) FAIL("%u Datensegmente passen nicht in die Datei", m->ndata);
    m->data = kzalloc(sizeof(struct vm_data) * (m->ndata ? m->ndata : 1));
    m->funcs = kzalloc(sizeof(struct vm_func) * m->nfuncs);
    if (!m->data || !m->funcs) FAIL("kein Speicher");
    for (uint16_t i = 0; i < m->ndata; i++) {
        struct vm_data *d = &m->data[i];
        d->offset = get32(&r);
        d->len = get32(&r);
        d->bytes = take(&r, d->len);
        if (!r.ok) FAIL("Datensegment %u abgeschnitten", i);
        if ((uint64_t)d->offset + d->len > m->mem_size) FAIL("Datensegment %u liegt außerhalb des Speichers", i);
    }
    for (uint16_t i = 0; i < m->nfuncs; i++) {
        struct vm_func *f = &m->funcs[i];
        ksnprintf(f->name, sizeof f->name, "f%u", i);
        f->nparams = get8(&r);
        const uint8_t *pt = take(&r, f->nparams);
        f->nresults = get8(&r);
        if (f->nresults > 1) FAIL("Funktion %u: höchstens ein Ergebnis", i);
        if (f->nresults) f->result_type = get8(&r);
        f->nlocals = get8(&r);
        const uint8_t *lt = take(&r, f->nlocals);
        f->code_len = get32(&r);
        f->code = take(&r, f->code_len);
        if (!r.ok) FAIL("Funktion %u abgeschnitten", i);
        if (f->nresults && f->result_type != VM_TYPE_I && f->result_type != VM_TYPE_H) FAIL("Funktion %u: Ergebnistyp", i);
        f->types = kmalloc((size_t)f->nparams + f->nlocals + 1);
        f->target = kzalloc(sizeof(uint32_t) * (f->code_len ? f->code_len : 1));
        if (!f->types || !f->target) FAIL("kein Speicher");
        memcpy(f->types, pt, f->nparams);
        memcpy(f->types + f->nparams, lt, f->nlocals);
        for (int k = 0; k < f->nparams + f->nlocals; k++) {
            if (f->types[k] != VM_TYPE_I && f->types[k] != VM_TYPE_H) FAIL("Funktion %u: Typ von Local %d", i, k);
        }
    }
    // optionale Namen — wenn da, dann vollständig
    if (r.pos < r.len) {
        for (uint16_t i = 0; i < m->nfuncs; i++) {
            uint8_t n = get8(&r);
            const uint8_t *s = take(&r, n);
            if (!r.ok) FAIL("Namensteil abgeschnitten");
            size_t k = n < sizeof m->funcs[i].name - 1 ? n : sizeof m->funcs[i].name - 1;
            for (size_t c = 0; c < k; c++) {
                // Namen landen in Fehlermeldungen auf der Konsole: nur druckbares ASCII,
                // sonst könnte ein Programm über seinen Namen Escape-Sequenzen einschleusen
                m->funcs[i].name[c] = (s[c] >= 0x20 && s[c] < 0x7F) ? (char)s[c] : '?';
            }
            m->funcs[i].name[k] = '\0';
        }
    }
    if (r.pos != r.len) FAIL("%lu unerklärte Byte am Ende", (uint64_t)(r.len - r.pos));

    struct vm_func *e = &m->funcs[m->entry];
    if (e->nparams != 0 || e->nresults != 1 || e->result_type != VM_TYPE_I) FAIL("%s muss () -> i sein", e->name);
    struct vscratch *vs = kmalloc(sizeof *vs);
    if (vs == NULL) FAIL("kein Speicher für den Verifier");
    for (uint16_t i = 0; i < m->nfuncs; i++) {
        if (!verify_func(m, &m->funcs[i], vs, err, errlen)) {
            kfree(vs);
            goto fail;
        }
    }
    kfree(vs);
    TRACE(TC_VM, "Verifier: Modul ok, %lu Funktionen, %lu Anweisungen, %lu Byte Speicher",
          (uint64_t)m->nfuncs, (uint64_t)m->ninstr, (uint64_t)m->mem_size);
    return m;

fail:
    TRACE(TC_VM, "Verifier: Modul abgelehnt");
    vm_module_free(m);
    return NULL;
}

void vm_module_free(struct vm_module *m) {
    if (m == NULL) return;
    if (m->funcs) {
        for (uint16_t i = 0; i < m->nfuncs; i++) {
            kfree(m->funcs[i].types);
            kfree(m->funcs[i].target);
        }
    }
    kfree(m->funcs);
    kfree(m->data);
    kfree(m->image);
    kfree(m);
}

/* ===== Task ================================================================ */

#define HANDLE_EMPTY CAP_HANDLE_NONE    // ungesetzter Handle-Local

struct vm_task *vm_task_new(struct vm_module *m) {
    struct vm_task *t = kzalloc(sizeof *t);
    if (t == NULL) return NULL;
    t->mod = m;
    t->disk_slot = -1;
    t->mem = kzalloc(m->mem_size ? m->mem_size : 1);
    t->mem_size = m->mem_size;
    t->mem_cap = m->mem_size;
    t->stack = kzalloc(sizeof(uint64_t) * VM_STACK_SLOTS);
    t->frames = kmalloc(sizeof(struct vm_frame) * VM_MAX_FRAMES);
    t->ctl = kmalloc(sizeof(struct vm_ctl) * VM_MAX_CTL);
    if (!t->mem || !t->stack || !t->frames || !t->ctl) {
        vm_task_free(t);
        return NULL;
    }
    for (uint16_t i = 0; i < m->ndata; i++) {
        memcpy(t->mem + m->data[i].offset, m->data[i].bytes, m->data[i].len);
    }
    // Start: ein Rahmen für main, Locals mit 0 (Handles: leer)
    struct vm_func *f = &m->funcs[m->entry];
    if ((uint32_t)f->nlocals + f->max_stack > VM_STACK_SLOTS || f->max_ctl > VM_MAX_CTL) {
        vm_task_free(t);    // kann mit den Grenzen des Verifiers nicht passieren — trotzdem prüfen
        return NULL;
    }
    t->frames[0] = (struct vm_frame){ .func = m->entry, .pc = 0, .locals = 0, .ctl_base = 0 };
    t->nframes = 1;
    for (uint32_t i = 0; i < f->nlocals; i++) {
        t->stack[t->sp++] = f->types[i] == VM_TYPE_H ? HANDLE_EMPTY : 0;
    }
    t->status = VM_RUNNING;
    return t;
}

void vm_task_free(struct vm_task *t) {
    if (t == NULL) return;
    blk_forget(t);                  // Etappe 14: laufende Platten-Aufträge gehören niemandem mehr
    cap_table_clear(&t->caps);      // alle Handles des Programms schließen
    kfree(t->mem);
    kfree(t->stack);
    kfree(t->frames);
    kfree(t->ctl);
    kfree(t);
}

/* ===== Handles: was ein Programm "draußen" tun kann ========================= */

/*
 * Text aus einem Programm ist nicht vertrauenswürdig: Steuerzeichen und
 * Escape-Sequenzen könnten die Konsole umstellen oder Kernel-Meldungen
 * fälschen. Erlaubt sind druckbare Zeichen, \n, \t, \b und vollständige,
 * gültige UTF-8-Zeichen (RFC 3629, ohne die Steuerzeichen U+0080–U+009F);
 * alles andere wird zu '?'.
 *
 * Endet ein write mitten in einem Zeichen, hebt der Task den Anfang auf
 * (t->u8) und setzt es mit dem nächsten write zusammen — so darf ein Programm
 * Byte für Byte schreiben. Auf die Konsole kommt nie ein halbes Zeichen: es
 * würde sonst den Anfang der nächsten (Kernel-)Ausgabe verschlucken.
 */
static int utf8_need(uint8_t c) {
    return c >= 0xC2 && c <= 0xDF ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
}

/* Könnten die k Bytes ab s der Anfang eines gültigen Zeichens sein (k kleiner als nötig)? */
static bool utf8_prefix_ok(const uint8_t *s, int k) {
    int need = utf8_need(s[0]);
    if (need == 0 || k >= need) {
        return false;
    }
    for (int j = 1; j < k; j++) {
        if ((s[j] & 0xC0) != 0x80) {
            return false;
        }
    }
    if (k >= 2) {   // RFC 3629: zweites Byte eingeschränkt (keine überlangen Formen, Surrogate, > U+10FFFF)
        uint8_t c = s[0];
        if ((c == 0xE0 && s[1] < 0xA0) || (c == 0xED && s[1] > 0x9F) || (c == 0xF0 && s[1] < 0x90) ||
            (c == 0xF4 && s[1] > 0x8F)) {
            return false;
        }
    }
    return true;
}

/* Länge des gültigen Zeichens ab s (2–4), 0 = ungültig oder unvollständig */
static int utf8_len(const uint8_t *s, uint64_t left) {
    int len = utf8_need(s[0]);
    if (len == 0 || (uint64_t)len > left || !utf8_prefix_ok(s, len - 1)) {
        return 0;
    }
    if ((s[len - 1] & 0xC0) != 0x80) {
        return 0;
    }
    if (s[0] == 0xC2 && s[1] < 0xA0) {
        return 0;       // U+0080–U+009F: C1-Steuerzeichen (0x9B wirkt in manchen Terminals wie ESC [)
    }
    return len;
}

/* Etappe 20b: wohin der gefilterte Text geht — Kernel-Konsole (term NULL) oder ein Terminal; das
   Haupt-Terminal zusätzlich über die serielle Schnittstelle */
static void sink(struct kobj *term, const char *buf, size_t k) {
    if (term == NULL || term_to_console(term)) {
        kwrite(buf, k);
        return;
    }
    term_write(term, buf, k);
    if (term == term_main()) {
        kwrite_serial(buf, k);
    }
}

static void console_write_untrusted(struct vm_task *t, struct kobj *term, const uint8_t *s, uint64_t n) {
    char buf[64];
    size_t k = 0;
    uint64_t i = 0;

    // 1. Ein Zeichen vom letzten write fertig machen
    if (t->u8n > 0) {
        int need = utf8_need(t->u8[0]);
        while (t->u8n < need && i < n && (s[i] & 0xC0) == 0x80) {
            t->u8[t->u8n++] = s[i++];
        }
        if (t->u8n < need && i == n && utf8_prefix_ok(t->u8, t->u8n)) {
            return;                             // immer noch nicht komplett: weiter aufheben
        }
        if (utf8_len(t->u8, t->u8n) == t->u8n) {
            for (int j = 0; j < t->u8n; j++) {
                buf[k++] = (char)t->u8[j];
            }
        } else {
            for (int j = 0; j < t->u8n; j++) {
                buf[k++] = '?';
            }
        }
        t->u8n = 0;
    }

    // 2. Der Rest
    while (i < n) {
        uint8_t c = s[i];
        if (k + 4 > sizeof buf) {
            sink(term, buf, k);
            k = 0;
        }
        if (c < 0x80) {
            buf[k++] = (c >= 0x20 && c != 0x7F) || c == '\n' || c == '\t' || c == '\b' ? (char)c : '?';
            i++;
            continue;
        }
        int len = utf8_len(s + i, n - i);
        if (len > 0) {
            for (int j = 0; j < len; j++) {
                buf[k++] = (char)s[i + j];
            }
            i += (uint64_t)len;
            continue;
        }
        if (utf8_prefix_ok(s + i, (int)(n - i))) {     // Anfang eines Zeichens ganz am Ende: aufheben
            while (i < n) {
                t->u8[t->u8n++] = s[i++];
            }
            break;
        }
        buf[k++] = '?';
        i++;
    }
    sink(term, buf, k);
}

static bool mem_range(struct vm_task *t, uint64_t adr, uint64_t len) {
    return adr <= t->mem_size && len <= t->mem_size - adr;
}

bool vm_mem_range(struct vm_task *t, uint64_t adr, uint64_t len) {
    return mem_range(t, adr, len);
}

/* Welche Rechte braucht Operation op auf einem Objekt dieses Typs? */
/*
 * Welches Recht braucht welche Operation? Eine Liste aller bekannten Operationen —
 * was hier fehlt, ist verboten (RIGHTS_UNKNOWN), statt aus Versehen ohne Recht zu laufen.
 */
#define RIGHTS_UNKNOWN UINT32_MAX
static uint32_t rights_needed(enum kobj_type type, bool callh, uint8_t op) {
    if (callh) {
        switch (type) {
        case KOBJ_CATALOG: return op == 0 ? CAP_R_READ : RIGHTS_UNKNOWN;               // open
        case KOBJ_CHANNEL: return op == 1 || op == 2 ? CAP_R_READ : RIGHTS_UNKNOWN;    // take, sender
        case KOBJ_DISK:    return op == 0 ? 0 : RIGHTS_UNKNOWN;                        // slice (Rechte bleiben)
        case KOBJ_HLIST:   return op == 0 ? CAP_R_READ : RIGHTS_UNKNOWN;               // get
        case KOBJ_BANK:    return op == 0 ? CAP_R_WRITE : RIGHTS_UNKNOWN;              // sub
        case KOBJ_CANVAS:  return op == 0 ? CAP_R_WRITE : RIGHTS_UNKNOWN;              // terminal (Etappe 20b)
        default:           return RIGHTS_UNKNOWN;
        }
    }
    switch (type) {
    case KOBJ_CONSOLE: return op == 0 || (op >= 2 && op <= 4) ? CAP_R_WRITE : op == 1 ? CAP_R_READ : RIGHTS_UNKNOWN;   // write, getc, push, redraw (Terminal), redirect (Konsole)
    case KOBJ_CLOCK:   return op <= 1 ? CAP_R_READ : RIGHTS_UNKNOWN;                           // now, sleep
    case KOBJ_CATALOG: return op == 1 || op == 2 ? CAP_R_READ : RIGHTS_UNKNOWN;                // count, name
    case KOBJ_TASK:    return op <= 1 ? CAP_R_READ : op == 2 ? CAP_R_WRITE : RIGHTS_UNKNOWN;   // wait, status, kill
    case KOBJ_CHANNEL: return op == 1 || (op >= 3 && op <= 6) ? CAP_R_READ : RIGHTS_UNKNOWN;    // recv, pending, handles, badge, recv_for
    case KOBJ_TASKLIST: return op == 0 ? CAP_R_READ : RIGHTS_UNKNOWN;                          // task_list
    case KOBJ_REVOKER: return op == 0 ? CAP_R_WRITE : op == 1 ? CAP_R_READ : RIGHTS_UNKNOWN;   // revoke, revoked
    case KOBJ_DISK:    return op == 0 ? 0 : op == 1 ? CAP_R_READ : op == 2 || op == 3 ? CAP_R_WRITE : RIGHTS_UNKNOWN; // size, read, write, flush
    case KOBJ_CHECKPOINT: return op == 0 ? CAP_R_WRITE : op == 1 ? CAP_R_READ : RIGHTS_UNKNOWN;  // checkpoint, last
    case KOBJ_HLIST:   return op == 0 ? 0 : RIGHTS_UNKNOWN;                                    // len
    case KOBJ_BANK:    return op <= 1 ? CAP_R_READ : op == 2 ? CAP_R_WRITE : RIGHTS_UNKNOWN;   // limit, used, destroy
    case KOBJ_NIC:     return op == 0 ? 0 : op == 1 || op == 3 ? CAP_R_READ : op == 2 ? CAP_R_WRITE : RIGHTS_UNKNOWN; // mac, recv, send, count
    case KOBJ_CANVAS:  return op <= 1 ? 0 : op <= 5 ? CAP_R_WRITE : op == 6 ? CAP_R_READ : RIGHTS_UNKNOWN;     // width, height, fill, blit, text, key, dirty
    case KOBJ_KEYBOARD: return op == 1 ? CAP_R_READ : op == 0 || op == 2 ? CAP_R_WRITE : RIGHTS_UNKNOWN;    // take, recv, release
    case KOBJ_SCREEN:  return op <= 1 ? 0 : op <= 8 ? CAP_R_WRITE : RIGHTS_UNKNOWN;     // width, height, take ... show, log
    case KOBJ_POINTER: return op == 0 ? CAP_R_READ : op == 1 ? 0 : RIGHTS_UNKNOWN;      // recv, present
    default:           return RIGHTS_UNKNOWN;
    }
}

/* Handle nachschlagen und prüfen, ob es für diese Operation die nötigen Rechte hat. */
static const char *lookup_for_op(struct vm_task *t, uint64_t h, bool callh, uint8_t op, struct cap_entry **e) {
    const char *err = cap_lookup(&t->caps, h, 0, e);
    if (err != NULL) {
        return err;
    }
    uint32_t need = rights_needed((*e)->obj->type, callh, op);
    if (need == RIGHTS_UNKNOWN) {
        return "dieses Objekt kennt diese Operation nicht";
    }
    return cap_lookup(&t->caps, h, need, e);
}

static const char *cap_call(struct vm_task *t, uint64_t h, uint8_t op, const uint64_t *a, uint8_t n, uint64_t *out) {
    struct cap_entry *e;
    const char *err = lookup_for_op(t, h, false, op, &e);
    if (err == CAP_ERR_REVOKED && op == 2 && n == 1) {
        *out = (uint64_t)-1;    // Etappe 20b: term_push auf ein widerrufenes Terminal — wie try_send kein Abbruch
        return NULL;            // (op 2 mit einem Argument gibt es nur beim Terminal: es ist eindeutig)
    }
    if (err == CAP_ERR_REVOKED && op == 6 && n == 1) {
        *out = 0;               // ebenso canvas.dirty: der Fenster-Dienst fragt fremde Leinwände
        return NULL;
    }
    if (err != NULL) {
        return err;
    }
    switch (e->obj->type) {
    case KOBJ_CONSOLE:
        if (op == 0 && n == 2) {            // write(adr, len)
            if (!mem_range(t, a[0], a[1])) return "write: Text liegt außerhalb des Programmspeichers";
            uint64_t len = a[1] < VM_WRITE_MAX ? a[1] : VM_WRITE_MAX;   // Rest: nächster Aufruf
            console_write_untrusted(t, term_is(e->obj) ? e->obj : NULL, t->mem + a[0], len);
            t->charge += len;       // Ausgabe kostet Budget: sonst flutet eine Schleife die Konsole
            *out = len;
            return NULL;
        }
        if (term_is(e->obj)) {
            return term_call(t, e, op, a, n, out);      // Etappe 20b: getc, push, redraw eines Terminals
        }
        if (op == 2 && n == 1) {
            *out = (uint64_t)-1;            // push auf die Text-Konsole: es gibt nichts hineinzulegen (kein Abbruch —
            return NULL;                    // der Desktop bekommt vielleicht eine Konsole statt eines Terminals)
        }
        if (op == 3 && n == 0) {
            *out = 0;                       // redraw: die Text-Konsole malt sich selbst
            return NULL;
        }
        if (op == 4 && n == 1) {            // Etappe 20b: redirect(platz) — die Konsole aufs Terminal umleiten
            if (!(e->rights & CAP_R_READ)) return "Handle hat kein Leserecht";
            // Nur die erste Shell (wer die Unterbrechung hat): sonst könnte ein Job mit +lesen Tastatur und
            // serielle Eingabe für immer auf sein eigenes Terminal lenken (Review-Fund)
            bool holds_intr = false;
            for (uint32_t s = 0; s < CAP_SLOTS; s++) {
                holds_intr |= t->caps.e[s].obj == kobj_interrupt();
            }
            if (!holds_intr) {
                *out = (uint64_t)-1;
                return NULL;
            }
            if ((int64_t)a[0] < 0) {
                term_set_main(NULL);        // zurück: Ein- und Ausgabe wieder an der Text-Konsole
                *out = 0;
                return NULL;
            }
            struct cap_entry *te;
            const char *err = a[0] < CAP_SLOTS ? cap_lookup(&t->caps, cap_from_slot(&t->caps, (uint32_t)a[0]), 0, &te)
                                               : "redirect: diesen Platz gibt es nicht";
            if (err != NULL) {
                return err;
            }
            if (!term_is(te->obj)) {
                return "redirect: das ist kein Terminal";
            }
            kobj_get(te->obj);
            term_set_main(te->obj);
            *out = 0;
            return NULL;
        }
        if (op == 1 && n == 0) {            // getc() — wartet auf eine Taste
            if (!irq_enabled()) return "getc: Interrupts sind aus — es käme nie eine Taste";
            t->block_obj = NULL;            // (Etappe 20b: NULL = die Tastatur, sonst ein Terminal)
            int32_t c = input_getc();
            if (c < 0) {
                t->block = BLOCK_KEY;       // schlafen legen; der Scheduler weckt bei einer Taste
                return VM_WOULD_BLOCK;
            }
            t->block = BLOCK_NONE;
            *out = (uint64_t)c;
            return NULL;
        }
        return "Konsole kennt diese Operation nicht";
    case KOBJ_CLOCK:
        if (op == 0 && n == 0) {
            *out = timer_now_us();
            return NULL;
        }
        if (op == 1 && n == 1) {            // sleep(ms)
            // Wiederholt nach dem Aufwachen: dann steht der Zeitpunkt schon fest
            if (t->block != BLOCK_TIME) {
                if ((int64_t)a[0] < 0 || a[0] > 24ull * 3600 * 1000) {
                    return "sleep: höchstens einen Tag, und nicht negativ";
                }
                t->block = BLOCK_TIME;
                t->block_until = timer_now_us() + a[0] * 1000;
                return VM_WOULD_BLOCK;
            }
            if (timer_now_us() < t->block_until) {
                return VM_WOULD_BLOCK;
            }
            t->block = BLOCK_NONE;
            *out = 0;
            return NULL;
        }
        return "Uhr kennt diese Operation nicht";
    case KOBJ_REVOKER:
        return revoke_call(t, e, op, a, n, out);
    case KOBJ_DISK:
        return disk_call(t, e, op, a, n, out);
    case KOBJ_CHECKPOINT:
        return ckpt_call(t, e, op, a, n, out);
    case KOBJ_HLIST:
        return hlist_call(t, e, op, a, n, out);
    case KOBJ_BANK:
        return bank_call(t, e, op, a, n, out);
    case KOBJ_NIC:
        return nic_call(t, e, op, a, n, out);
    case KOBJ_CANVAS:
        return canvas_call(t, e, op, a, n, out);
    case KOBJ_SCREEN:
        return screen_call(t, e, op, a, n, out);
    case KOBJ_POINTER:
        return mouse_call(t, e, op, a, n, out);
    case KOBJ_KEYBOARD:
        return kbd_call(t, e, op, a, n, out);
    default:
        return kobj_call(t, e, op, a, n, out);
    }
}

/* ===== Interpreter ========================================================== */

static enum vm_status trap(struct vm_task *t, const char *why, uint16_t func, uint32_t pc) {
    // Leeres Handle benutzt, und vorher ist open/spawn gescheitert? Dann ist DAS der eigentliche
    // Grund (typisch: spawn(open(kat, "x"), ...) ohne is_none) — mit in die Meldung.
    if (t->last_err[0] && (strcmp(why, CAP_ERR_EMPTY) == 0 || strcmp(why, SPAWN_ERR_EMPTY) == 0)) {
        ksnprintf(t->trap_buf, sizeof t->trap_buf, "%s — zuvor gescheitert: %s", why, t->last_err);
        why = t->trap_buf;
    }
    t->status = VM_TRAP;
    t->trap = why;
    t->trap_func = func;
    t->trap_pc = pc;
    TRACE(TC_VM, "Programm abgebrochen nach %lu Anweisungen (Funktion %lu, Byte %lu)", t->executed,
          (uint64_t)func, (uint64_t)pc);
    return VM_TRAP;
}

enum vm_status vm_run(struct vm_task *t, uint64_t budget) {
    struct vm_module *m = t->mod;
    uint64_t *S = t->stack;

    if (t->status == VM_BLOCKED) {
        t->status = VM_RUNNING;     // die blockierte Anweisung wird jetzt wiederholt
    }

    while (t->status == VM_RUNNING) {
        struct vm_frame *fr = &t->frames[t->nframes - 1];
        struct vm_func *f = &m->funcs[fr->func];
        uint32_t pc = fr->pc;
        uint8_t op = f->code[pc];
        const uint8_t *im = f->code + pc + 1;
        uint32_t next = pc + 1 + (uint32_t)imm_len(op);   // Verifier garantiert: liegt im Code

        if (t->charge != 0) {
            // teure Operationen (Ausgabe) zählen wie mehrere Anweisungen: 1 pro Byte
            uint64_t c = t->charge < budget ? t->charge : budget;
            budget -= c;
            t->charge -= c;
            t->executed += c;
        }
        if (budget-- == 0) {
            return VM_RUNNING;      // Budget für diesen Lauf verbraucht — der Aufrufer entscheidet
        }
        if (vm_preempt) {
            vm_preempt = false;     // der Timer hat getickt: abgeben, andere Tasks sind dran
            return VM_RUNNING;
        }
        t->executed++;
        if (t->logging && t->nlog < sizeof t->log / sizeof t->log[0]) {
            t->log[t->nlog++] = (typeof(t->log[0])){ fr->func, pc, op,
                t->sp > fr->locals + f->nlocals + f->nparams ? S[t->sp - 1] : 0,
                t->sp - fr->locals - f->nparams - f->nlocals };
        }

        uint64_t a, b;
        switch (op) {
        case OP_UNREACHABLE: return trap(t, "unreachable erreicht", fr->func, pc);
        case OP_TRAP: {
            // Absichtlicher Abbruch mit Grund (z. B. von VL eingefügte Prüfungen)
            static const char *const why[] = { "trap", "Index außerhalb des Puffers", "abort() aufgerufen",
                                               "Index außerhalb des Textes", "Index außerhalb des Feldes",
                                               "Bereich ungültig (a..b)",
                                               "Handle ist von der falschen Art für diese Operation" };
            return trap(t, im[0] < sizeof why / sizeof why[0] ? why[im[0]] : "trap", fr->func, pc);
        }
        case OP_NOP: break;
        case OP_DROP: t->sp--; break;
        case OP_DUP: S[t->sp] = S[t->sp - 1]; t->sp++; break;
        case OP_SWAP: a = S[t->sp - 1]; S[t->sp - 1] = S[t->sp - 2]; S[t->sp - 2] = a; break;
        case OP_CONST: S[t->sp++] = rd64(im); break;
        case OP_LGET: S[t->sp++] = S[fr->locals + im[0]]; break;
        case OP_LSET: S[fr->locals + im[0]] = S[--t->sp]; break;
        case OP_LTEE: S[fr->locals + im[0]] = S[t->sp - 1]; break;

#define BIN(expr) b = S[--t->sp]; a = S[t->sp - 1]; S[t->sp - 1] = (expr); break
        case OP_ADD:  BIN(a + b);
        case OP_SUB:  BIN(a - b);
        case OP_MUL:  BIN(a * b);
        case OP_AND:  BIN(a & b);
        case OP_OR:   BIN(a | b);
        case OP_XOR:  BIN(a ^ b);
        case OP_SHL:  BIN(a << (b & 63));
        case OP_SHRS: BIN((uint64_t)((int64_t)a >> (b & 63)));
        case OP_SHRU: BIN(a >> (b & 63));
        case OP_EQ:   BIN(a == b);
        case OP_NE:   BIN(a != b);
        case OP_LTS:  BIN((int64_t)a < (int64_t)b);
        case OP_GTS:  BIN((int64_t)a > (int64_t)b);
        case OP_LES:  BIN((int64_t)a <= (int64_t)b);
        case OP_GES:  BIN((int64_t)a >= (int64_t)b);
        case OP_LTU:  BIN(a < b);
        case OP_GTU:  BIN(a > b);
#undef BIN
        case OP_DIVS: case OP_REMS: case OP_DIVU: case OP_REMU:
            b = S[t->sp - 1]; a = S[t->sp - 2];
            if (b == 0) return trap(t, "Division durch 0", fr->func, pc);
            if ((op == OP_DIVS || op == OP_REMS) && (int64_t)a == INT64_MIN && (int64_t)b == -1) {
                return trap(t, "Überlauf bei Division (INT64_MIN / -1)", fr->func, pc);
            }
            t->sp--;
            S[t->sp - 1] = op == OP_DIVS ? (uint64_t)((int64_t)a / (int64_t)b)
                         : op == OP_REMS ? (uint64_t)((int64_t)a % (int64_t)b)
                         : op == OP_DIVU ? a / b : a % b;
            break;
        case OP_EQZ: S[t->sp - 1] = S[t->sp - 1] == 0; break;

        case OP_LOAD8: case OP_LOAD64: case OP_STORE8: case OP_STORE64: {
            bool store = op == OP_STORE8 || op == OP_STORE64;
            uint64_t size = (op == OP_LOAD8 || op == OP_STORE8) ? 1 : 8;
            uint64_t val = store ? S[--t->sp] : 0;
            uint64_t adr = S[--t->sp] + rd32(im);
            if (adr < rd32(im) || !mem_range(t, adr, size)) {      // auch Überlauf der Addition abfangen
                return trap(t, "Speicherzugriff außerhalb des Programmspeichers", fr->func, pc);
            }
            if (store) {
                memcpy(t->mem + adr, &val, size);
            } else {
                uint64_t v = 0;
                memcpy(&v, t->mem + adr, size);
                S[t->sp++] = v;
            }
            break;
        }
        case OP_MEMSIZE: S[t->sp++] = t->mem_size; break;

        case OP_BLOCK: case OP_LOOP: case OP_IF: {
            if (op == OP_IF && S[--t->sp] == 0) {
                // falsch: zum else (dahinter weiter) oder zum end (dort wird der Block geschlossen)
                uint32_t to = f->target[pc];
                if (f->code[to] == OP_ELSE) {
                    t->ctl[t->nctl++] = (struct vm_ctl){ OP_IF, im[0] != VM_TYPE_NONE, t->sp, f->target[to] };
                    fr->pc = to + 1;
                } else {
                    fr->pc = to + 1;    // if ohne else und ohne Ergebnis: einfach dahinter
                }
                continue;
            }
            uint32_t end = f->target[pc];
            if (op == OP_IF && f->code[end] == OP_ELSE) {
                end = f->target[end];
            }
            t->ctl[t->nctl++] = (struct vm_ctl){ op, op != OP_LOOP && im[0] != VM_TYPE_NONE, t->sp,
                                                 op == OP_LOOP ? next : end };
            break;
        }
        case OP_ELSE:
            // Ende des then-Zweigs: hinter das end springen und den Block schließen
            fr->pc = t->ctl[t->nctl - 1].target + 1;
            t->nctl--;
            continue;
        case OP_END:
            if (t->nctl > fr->ctl_base) {
                t->nctl--;          // Block regulär verlassen: Ergebnis liegt schon richtig
                break;
            }
            goto do_return;         // end der Funktion
        case OP_BR: case OP_BRIF: {
            if (op == OP_BRIF && S[--t->sp] == 0) {
                break;
            }
            uint32_t depth = im[0];
            if (depth >= t->nctl - fr->ctl_base) {
                goto do_return;     // Sprung auf den Funktionsrumpf = return
            }
            struct vm_ctl *c = &t->ctl[t->nctl - 1 - depth];
            if (c->kind == OP_LOOP) {
                t->sp = c->height;
                t->nctl -= depth;   // die Schleife selbst bleibt offen
                fr->pc = c->target;
            } else {
                if (c->arity) {
                    S[c->height] = S[t->sp - 1];
                }
                t->sp = c->height + c->arity;
                fr->pc = c->target + 1;
                t->nctl -= depth + 1;
            }
            continue;
        }
        case OP_RETURN:
        do_return: {
            uint64_t result = f->nresults ? S[t->sp - 1] : 0;
            t->sp = fr->locals;     // Locals und Parameter verwerfen
            t->nctl = fr->ctl_base;
            t->nframes--;
            if (f->nresults) {
                S[t->sp++] = result;
            }
            if (t->nframes == 0) {
                t->status = VM_DONE;
                t->exit_code = (int64_t)result;
                TRACE(TC_VM, "Programm beendet nach %lu Anweisungen, Exit-Code %lu", t->executed, result);
                return VM_DONE;
            }
            continue;               // weiter beim Aufrufer (dessen pc zeigt schon hinter das call)
        }
        case OP_CALL: {
            uint16_t ci = rd16(im);
            struct vm_func *c = &m->funcs[ci];
            uint32_t base = t->sp - c->nparams;
            if (t->nframes >= VM_MAX_FRAMES) {
                return trap(t, "Aufrufe zu tief verschachtelt (Rekursion ohne Ende?)", fr->func, pc);
            }
            if ((uint64_t)base + c->nparams + c->nlocals + c->max_stack > VM_STACK_SLOTS
                || t->nctl + c->max_ctl > VM_MAX_CTL) {
                return trap(t, "Stapel voll", fr->func, pc);
            }
            fr->pc = next;
            for (uint32_t i = 0; i < c->nlocals; i++) {
                S[t->sp++] = c->types[c->nparams + i] == VM_TYPE_H ? HANDLE_EMPTY : 0;
            }
            t->frames[t->nframes++] = (struct vm_frame){ ci, 0, base, t->nctl };
            if (t->nframes > t->max_frames_seen) t->max_frames_seen = t->nframes;
            continue;
        }
        case OP_CAPGET: {
            cap_handle h = cap_from_slot(&t->caps, im[0]);
            if (h == CAP_HANDLE_NONE) {
                return trap(t, "cap.get: Handle-Platz ist leer", fr->func, pc);
            }
            S[t->sp++] = h;
            break;
        }
        case OP_CAPRESTRICT: {
            uint64_t mask = S[--t->sp];
            const char *err;
            cap_handle n = cap_restrict(&t->caps, S[t->sp - 1], (uint32_t)(mask & CAP_R_ALL), &err);
            if (n == CAP_HANDLE_NONE) {
                return trap(t, err, fr->func, pc);
            }
            S[t->sp - 1] = n;
            break;
        }
        case OP_CAPDROP: {
            cap_handle h = S[--t->sp];
            if (h == CAP_HANDLE_NONE) {
                break;          // das leere Handle schließen: nichts zu tun
            }
            const char *err = cap_drop(&t->caps, h);
            if (err != NULL) {
                return trap(t, err, fr->func, pc);
            }
            break;
        }
        case OP_CAPRIGHTS: case OP_CAPTYPE: {
            if (S[t->sp - 1] == CAP_HANDLE_NONE) {
                S[t->sp - 1] = 0;       // leeres Handle: keine Rechte, Typ 0 (Typ 0 = "leer"; Rechte 0 gibt es auch bei echten)
                break;
            }
            struct cap_entry *e;
            const char *err = cap_lookup(&t->caps, S[t->sp - 1], 0, &e);
            if (err == CAP_ERR_REVOKED) {
                S[t->sp - 1] = 0;       // widerrufen: so gut wie leer (is_none ist wahr) — so kann man es prüfen
                break;
            }
            if (err != NULL) {
                return trap(t, err, fr->func, pc);
            }
            S[t->sp - 1] = op == OP_CAPRIGHTS ? e->rights : (uint64_t)e->obj->type;
            break;
        }
        case OP_CAPCALL: case OP_CAPCALLH: {
            // Argumente lesen, aber erst bei Erfolg vom Stapel nehmen: muss der Aufruf warten,
            // bleibt alles, wie es war, und die Anweisung läuft nach dem Aufwachen noch einmal.
            uint8_t n = im[1];
            const uint64_t *args = &S[t->sp - n];
            uint64_t h = S[t->sp - n - 1], out = 0;
            const char *why;
            if (op == OP_CAPCALL) {
                why = cap_call(t, h, im[0], args, n, &out);
            } else {
                struct cap_entry *e;
                why = lookup_for_op(t, h, true, im[0], &e);
                if (why == NULL) {
                    why = e->obj->type == KOBJ_DISK  ? disk_callh(t, e, im[0], args, n, &out)
                        : e->obj->type == KOBJ_HLIST ? hlist_callh(t, e, im[0], args, n, &out)
                        : e->obj->type == KOBJ_BANK  ? bank_callh(t, e, im[0], args, n, &out)
                        : e->obj->type == KOBJ_CANVAS ? canvas_callh(t, e, im[0], args, n, &out)
                                                     : kobj_callh(t, e, im[0], args, n, &out);
                }
            }
            if (why == VM_WOULD_BLOCK) {
                t->status = VM_BLOCKED;
                return VM_BLOCKED;
            }
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp -= n + 1;
            S[t->sp++] = out;
            break;
        }
        case OP_CHANNEW: {
            const char *why = NULL;
            cap_handle h = chan_new(t, &why);
            if (why != NULL) {                  // Etappe 17: Bank voll -> leeres Handle, kein Abbruch
                return trap(t, why, fr->func, pc);
            }
            S[t->sp++] = h;
            break;
        }
        case OP_CHANSEND:
        case OP_CHANTRY: {
            uint8_t n = im[0];
            uint64_t *a = &S[t->sp - n - 3];        // [Kanal, Adresse, Länge, Handles...]
            uint64_t res = 0;
            const char *why = chan_send(t, a[0], a[1], a[2], &a[3], n, op == OP_CHANTRY, &res);
            if (why == VM_WOULD_BLOCK) {
                t->status = VM_BLOCKED;
                return VM_BLOCKED;
            }
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp -= n + 3;
            S[t->sp++] = res;
            break;
        }
        case OP_SPAWNB: {           // [Bank, Programm, h1 .. hn] -> [Task in dieser Bank]
            uint8_t n = im[0];
            cap_handle out;
            const char *why = task_spawn_in(t, S[t->sp - n - 2], S[t->sp - n - 1], &S[t->sp - n], n, &out);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp -= n + 2;
            S[t->sp++] = out;
            break;
        }
        case OP_MEMGROW: {          // [Seiten] -> [alte Größe in Seiten, -1 = geht nicht]
            S[t->sp - 1] = (uint64_t)bank_grow(t, S[t->sp - 1]);
            break;
        }
        case OP_SPAWN: {
            uint8_t n = im[0];
            cap_handle out;
            const char *why = task_spawn_vm(t, S[t->sp - n - 1], &S[t->sp - n], n, &out);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp -= n + 1;
            S[t->sp++] = out;
            break;
        }
        case OP_CAPNONE:
            S[t->sp++] = CAP_HANDLE_NONE;
            break;
        case OP_ERRTEXT: {          // [Adresse, max] -> [Länge]: Grund des letzten leeren Handles
            uint64_t max = S[--t->sp], adr = S[t->sp - 1];
            if (!mem_range(t, adr, max)) {
                return trap(t, "err.text: Ziel liegt außerhalb des Programmspeichers", fr->func, pc);
            }
            uint64_t len = strlen(t->last_err);
            if (len > max) {
                len = max;
            }
            memcpy(t->mem + adr, t->last_err, len);
            S[t->sp - 1] = len;
            break;
        }
        case OP_EVBIND: {           // notify(quelle, sendeende, marke)
            uint64_t tag = S[t->sp - 1];
            const char *why = event_bind(t, S[t->sp - 3], S[t->sp - 2], tag);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp -= 3;
            break;
        }
        case OP_CAPAT: {            // eigenes Handle über die Platznummer (wie eine CPtr in seL4)
            uint64_t slot = S[t->sp - 1];
            cap_handle h = slot < CAP_SLOTS ? cap_from_slot(&t->caps, (uint32_t)slot) : CAP_HANDLE_NONE;
            for (uint8_t i = 0; i < t->inbox_n; i++) {
                if (t->inbox[i] == h) {
                    h = CAP_HANDLE_NONE;    // noch nicht mit take abgeholt: das bleibt take vorbehalten
                }
            }
            S[t->sp - 1] = h;
            break;
        }
        case OP_CAPREVOKER: {
            const char *why = NULL;
            cap_handle h = revoke_new(t, &why);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            S[t->sp++] = h;
            break;
        }
        case OP_CAPWRAP: {          // [h, Widerrufer] -> [Kopie von h, die am Widerrufer hängt]
            cap_handle out;
            const char *why = revoke_wrap(t, S[t->sp - 2], S[t->sp - 1], &out);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp--;
            S[t->sp - 1] = out;
            break;
        }
        case OP_GFXNEW: {           // Etappe 20: [b, h] -> [neue Leinwand] (leer: Bank voll, last_error)
            const char *why;
            cap_handle h = gfx_new(t, S[t->sp - 2], S[t->sp - 1], &why);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp--;
            S[t->sp - 1] = h;
            break;
        }
        case OP_GFXDRAW: {          // Etappe 20: [Bildschirm, Leinwand, x, y, sx, sy, b, h] -> []
            const char *why = gfx_draw(t, S[t->sp - 8], S[t->sp - 7], &S[t->sp - 6]);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp -= 8;
            break;
        }
        case OP_CHANOWNS: {         // Etappe 19: [h, Empfangsende] -> [1, wenn h ein Sendeende dieses Kanals ist]
            uint64_t res;
            const char *why = chan_owns(t, S[t->sp - 2], S[t->sp - 1], &res);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp--;
            S[t->sp - 1] = res;
            break;
        }
        case OP_LISTNEW: {          // [n] -> [neue Handle-Liste mit n Plätzen]
            const char *why;
            cap_handle h = hlist_new(t, S[t->sp - 1], &why);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            S[t->sp - 1] = h;
            break;
        }
        case OP_LISTPUT: {          // [Liste, i, h] -> []: Kopie von h in Platz i (das leere Handle leert ihn)
            const char *why = hlist_put(t, S[t->sp - 3], S[t->sp - 2], S[t->sp - 1]);
            if (why != NULL) {
                return trap(t, why, fr->func, pc);
            }
            t->sp -= 3;
            break;
        }
        case OP_CAPSLOT: {
            struct cap_entry *e;
            const char *err = cap_lookup(&t->caps, S[t->sp - 1], 0, &e);
            if (err != NULL) {
                return trap(t, err, fr->func, pc);
            }
            S[t->sp - 1] = S[t->sp - 1] & 0xFF;
            break;
        }
        default:
            return trap(t, "unbekannter Opcode (Verifier-Fehler!)", fr->func, pc);
        }
        fr->pc = next;
    }
    return t->status;
}
