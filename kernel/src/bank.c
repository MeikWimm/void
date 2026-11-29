#include "bank.h"
#include "chan.h"
#include "ckpt.h"
#include "heap.h"
#include "hlist.h"
#include "kstring.h"
#include "pmm.h"
#include "revoke.h"
#include "task.h"
#include "trace.h"

/*
 * Speicherbänke (bank.h). Jede Bank führt eine Liste ihrer Abrechnungen (struct bank_charge):
 * eine steckt in jedem Objekt, das aus ihr bezahlt ist — in einem Task, einem Kanal, einer
 * Liste ... — und eine Unter-Bank steht mit ihrer Reservierung darin. Zerstören heißt: die
 * Liste ablaufen und alles beenden, was darin steht.
 *
 * Jede Abrechnung hält einen Verweis auf ihre Bank: eine Bank lebt, solange etwas aus ihr
 * bezahlt ist oder jemand ein Handle auf sie hat. Wird sie frei, gibt sie ihre Reservierung an
 * die Bank darüber zurück.
 */

#define MAX_DEPTH 8             // so tief dürfen Unter-Bänke verschachtelt sein

struct bank {
    struct kobj         obj;
    uint32_t            id;
    uint32_t            depth;
    uint64_t            limit, used;    // used: was aus ihr bezahlt ist, samt Reservierungen der Unter-Bänke
    bool                destroyed;
    bool                root;
    struct bank_charge  reserve;        // ihre Reservierung in der Bank darüber (die Wurzel hat keine)
    struct bank_charge *charges;        // alles, was aus ihr bezahlt ist
    struct bank        *prev, *next;    // alle Bänke außer der Wurzel (Sicherung)
    uint32_t            ckpt_idx;
};

static struct bank root;
static struct bank *all;
static struct bank_stats st;
static uint32_t next_id = 1;

static struct bank *B(const struct kobj *o) {
    return o->data;
}

bool bank_is(const struct kobj *o) {
    return o != NULL && o->type == KOBJ_BANK;
}

struct kobj *kobj_bank_root(void) {
    return &root.obj;
}

void bank_init(void) {
    struct pmm_stats ps = pmm_stats();
    root = (struct bank){ .obj = { .type = KOBJ_BANK, .refs = 1, .name = "Speicherbank (Wurzel)", .data = &root },
                          .id = 0, .root = true };
    root.limit = ps.free_pages * 4096 / 4 * 3;     // drei Viertel des freien Speichers: der Rest bleibt dem Kernel
    TRACE(TC_VM, "Wurzel-Bank: %lu KiB", root.limit / 1024);
}

uint64_t bank_limit(const struct kobj *b) { return B(b)->limit; }
uint64_t bank_used(const struct kobj *b)  { return B(b)->used; }
uint32_t bank_id(const struct kobj *b)    { return B(b)->id; }

const struct bank_stats *bank_stats(void) {
    st.root_limit = root.limit;
    st.root_used = root.used;
    return &st;
}

uint64_t bank_task_bytes(uint64_t mem_size) {
    return mem_size + sizeof(struct vm_task) + sizeof(uint64_t) * VM_STACK_SLOTS +
           sizeof(struct vm_frame) * VM_MAX_FRAMES + sizeof(struct vm_ctl) * VM_MAX_CTL;
}

/* ===== Abrechnen ============================================================== */

struct kobj *bank_of(const struct vm_task *t) {
    if (t == NULL || t->owner == NULL) {
        return NULL;
    }
    return task_charge(t->owner)->bank;
}

static bool room(const struct bank *b, uint64_t bytes) {
    return !b->destroyed && bytes <= b->limit && b->used <= b->limit - bytes;
}

const char *bank_full_reason(struct kobj *bank, uint64_t bytes) {
    static char why[96];
    const struct bank *b = B(bank);
    if (b->destroyed) {
        return "die Speicherbank ist zerstört";
    }
    ksnprintf(why, sizeof why, "Speicherbank voll (%lu von %lu KiB belegt, %lu KiB gebraucht)",
              b->used / 1024, b->limit / 1024, (bytes + 1023) / 1024);
    return why;
}

static void link(struct bank *b, struct bank_charge *c) {
    c->prev = NULL;
    c->next = b->charges;
    if (b->charges != NULL) b->charges->prev = c;
    b->charges = c;
}

static void attach(struct bank_charge *c, struct kobj *bank, uint64_t bytes) {
    struct bank *b = B(bank);
    b->used += bytes;
    c->bank = bank;
    c->bytes = bytes;
    c->hit = false;
    kobj_get(bank);
    link(b, c);
}

bool bank_charge(struct bank_charge *c, struct kobj *bank, uint64_t bytes, struct kobj *o0, struct kobj *o1,
                 struct task *task) {
    *c = (struct bank_charge){ .obj = { o0, o1 }, .task = task };
    if (bank == NULL) {
        return true;
    }
    if (!room(B(bank), bytes)) {
        st.refused++;
        return false;
    }
    attach(c, bank, bytes);
    return true;
}

bool bank_charge_more(struct bank_charge *c, uint64_t more) {
    if (c->bank == NULL) {
        return true;
    }
    struct bank *b = B(c->bank);
    if (!room(b, more)) {
        st.refused++;
        return false;
    }
    b->used += more;
    c->bytes += more;
    return true;
}

static void charge_less(struct bank_charge *c, uint64_t less) {
    if (c->bank != NULL) {
        B(c->bank)->used -= less;
        c->bytes -= less;
    }
}

void bank_uncharge(struct bank_charge *c) {
    if (c->bank == NULL) {
        return;
    }
    struct kobj *bank = c->bank;
    struct bank *b = B(bank);
    if (c->prev != NULL) c->prev->next = c->next;
    else b->charges = c->next;
    if (c->next != NULL) c->next->prev = c->prev;
    b->used -= c->bytes;
    c->bank = NULL;
    c->bytes = 0;
    kobj_put(bank);             // zuletzt: kann die Bank freigeben (und deren Reservierung zurückgeben)
}

/* ===== Bänke anlegen und freigeben ============================================= */

static void bank_release(struct kobj *o) {
    struct bank *b = o->data;
    TRACE(TC_VM, "Speicherbank %lu freigegeben", (uint64_t)b->id);
    if (b->prev != NULL) b->prev->next = b->next;
    else all = b->next;
    if (b->next != NULL) b->next->prev = b->prev;
    st.alive--;
    bank_uncharge(&b->reserve); // die Reservierung geht an die Bank darüber zurück
    kfree(b);
}

static struct bank *make(uint32_t id, uint64_t limit, uint32_t depth) {
    struct bank *b = kzalloc(sizeof *b);
    if (b == NULL) {
        return NULL;
    }
    b->obj = (struct kobj){ .type = KOBJ_BANK, .refs = 0, .name = "Speicherbank", .release = bank_release, .data = b };
    b->id = id;
    b->limit = limit;
    b->depth = depth;
    b->next = all;
    if (all != NULL) all->prev = b;
    all = b;
    st.alive++;
    return b;
}

/* Unter-Bank mit limit Bytes aus parent; NULL + *why, wenn es nicht geht */
static struct kobj *sub(struct kobj *parent, uint64_t limit, const char **why) {
    struct bank *p = B(parent);
    if (p->depth + 1 > MAX_DEPTH) {
        *why = "sub: Speicherbänke sind höchstens 8 Ebenen tief";
        return NULL;
    }
    uint64_t need = limit + sizeof(struct bank);
    if (limit > p->limit || !room(p, need)) {
        st.refused++;
        *why = bank_full_reason(parent, need);
        return NULL;
    }
    struct bank *b = make(next_id++, limit, p->depth + 1);
    if (b == NULL) {
        *why = "sub: kein Speicher";
        return NULL;
    }
    bank_charge(&b->reserve, parent, need, &b->obj, NULL, NULL);
    st.created++;
    TRACE(TC_VM, "Speicherbank %lu angelegt: %lu KiB aus Bank %lu", (uint64_t)b->id, limit / 1024, (uint64_t)p->id);
    return &b->obj;
}

/* ===== Zerstören =============================================================== */

/* Liegt die eigene Bank des Aufrufers in b (oder ist sie b)? Dann würde er sich selbst beenden */
static bool inside(const struct vm_task *t, const struct kobj *b) {
    for (struct kobj *x = bank_of(t); x != NULL; x = B(x)->reserve.bank) {
        if (x == b) {
            return true;
        }
    }
    return false;
}

static void hold(struct kobj *o, bool *held) {
    *held = o != NULL && o->refs > 0;   // ein Kanal-Ende mit 0 Verweisen ist schon tot: nicht anfassen
    if (*held) {
        kobj_get(o);
    }
}

void bank_destroy(struct kobj *bank, uint32_t *ntasks, uint32_t *nhandles) {
    struct bank *b = B(bank);
    if (b->destroyed || b->root) {
        return;
    }
    b->destroyed = true;
    st.destroyed++;
    kobj_get(bank);             // während des Abbaus nicht freigeben
    for (;;) {
        // Immer wieder von vorn: jedes Beenden kann andere Einträge entfernen (auch den nächsten)
        struct bank_charge *c = b->charges;
        while (c != NULL && c->hit) {
            c = c->next;
        }
        if (c == NULL) {
            break;
        }
        c->hit = true;
        if (c->task != NULL) {
            if (task_end_by_bank(c->task, b->id)) {     // nimmt die Abrechnung (c) mit
                (*ntasks)++;
            }
            continue;
        }
        bool h0, h1;
        struct kobj *o0 = c->obj[0], *o1 = c->obj[1];
        hold(o0, &h0);
        hold(o1, &h1);
        if (bank_is(o0)) {
            bank_destroy(o0, ntasks, nhandles);         // erst alles darunter
        } else if (o0 != NULL && o0->type == KOBJ_REVOKER) {
            revoke_now(o0, NULL);                       // was über ihn verliehen ist, geht mit
        }
        struct cap_cut cut = { .obj = { h0 ? o0 : NULL, h1 ? o1 : NULL } };
        *nhandles += revoke_cut(&cut, NULL);
        // c steckt im Objekt: nach diesen put kann es schon freigegeben sein
        if (h0) kobj_put(o0);
        if (h1) kobj_put(o1);
    }
    TRACE(TC_VM, "Speicherbank %lu zerstört: %lu Task(s) beendet, %lu Handle(s) abgeschnitten", (uint64_t)b->id,
          (uint64_t)*ntasks, (uint64_t)*nhandles);
    kobj_put(bank);
}

/* ===== Programmspeicher wachsen lassen ========================================== */

int64_t bank_grow(struct vm_task *t, uint64_t pages) {
    uint64_t old = t->mem_size;
    if (pages == 0) {
        return (int64_t)(old / BANK_PAGE);
    }
    if (pages > VM_GROW_MAX / BANK_PAGE || old + pages * BANK_PAGE > VM_GROW_MAX) {
        return -1;
    }
    uint64_t more = pages * BANK_PAGE;
    struct bank_charge *c = t->owner != NULL ? task_charge(t->owner) : NULL;
    if (c != NULL && !bank_charge_more(c, more)) {
        ksnprintf(t->last_err, sizeof t->last_err, "mem.grow: %s", bank_full_reason(c->bank, more));
        return -1;
    }
    uint8_t *mem = kzalloc(old + more);
    if (mem == NULL) {
        if (c != NULL) {
            charge_less(c, more);
        }
        ksnprintf(t->last_err, sizeof t->last_err, "mem.grow: kein Speicher im Kernel");
        return -1;
    }
    memcpy(mem, t->mem, old);
    kfree(t->mem);
    t->mem = mem;
    t->mem_size = (uint32_t)(old + more);
    st.grown_pages += pages;
    return (int64_t)(old / BANK_PAGE);
}

/* ===== Operationen ================================================================ */

const char *bank_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out) {
    (void)a;
    struct kobj *bank = e->obj;
    if (op == 0 && n == 0) {            // limit()
        *out = B(bank)->limit;
        return NULL;
    }
    if (op == 1 && n == 0) {            // used()
        *out = B(bank)->used;
        return NULL;
    }
    if (op == 2 && n == 0) {            // destroy() -> Tasks beendet, -1 = die eigene Bank (oder darüber)
        if (B(bank)->root || inside(t, bank)) {
            *out = (uint64_t)-1;
            return NULL;
        }
        uint32_t nt = 0, nh = 0;
        bank_destroy(bank, &nt, &nh);   // e kann danach ein Grabstein sein: nicht mehr anfassen
        *out = nt;
        return NULL;
    }
    return "Speicherbank kennt diese Operation nicht";
}

const char *bank_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       uint64_t *out) {
    if (op == 0 && n == 1) {            // sub(bytes) -> neue Bank (leeres Handle, wenn es nicht reicht)
        const char *why = NULL;
        struct kobj *nb = sub(e->obj, a[0], &why);
        if (nb == NULL) {
            ksnprintf(t->last_err, sizeof t->last_err, "%s", why);
            *out = CAP_HANDLE_NONE;
            return NULL;
        }
        *out = cap_install(&t->caps, nb, CAP_R_ALL);
        if (*out == CAP_HANDLE_NONE) {
            kobj_get(nb);
            kobj_put(nb);               // niemand hält sie: Reservierung gleich zurück
            ksnprintf(t->last_err, sizeof t->last_err, "sub: Handle-Tabelle ist voll");
            return NULL;
        }
        t->last_err[0] = '\0';
        return NULL;
    }
    return "Speicherbank kennt diese Operation nicht";
}

/* ===== Etappe 15: sichern und laden ============================================== */

struct bank_charge *bank_charge_of(struct kobj *o) {
    switch (o->type) {
    case KOBJ_TASK:     return task_charge(o->data);
    case KOBJ_CHANNEL:  return chan_charge(o);
    case KOBJ_HLIST:    return hlist_charge(o);
    case KOBJ_REVOKER:  return revoker_charge(o);
    case KOBJ_PROGRAM:  return program_charge(o);
    case KOBJ_BANK:     return B(o)->root ? NULL : &B(o)->reserve;
    default:            return NULL;
    }
}

void bank_ckpt_collect(struct ckpt_w *w) {
    ckpt_collect(w, &root.obj);
    for (struct bank *b = all; b != NULL; b = b->next) {
        ckpt_collect(w, &b->obj);
    }
}

void bank_ckpt_write(struct ckpt_w *w, const struct kobj *o) {
    const struct bank *b = B(o);
    ckpt_w8(w, b->root);
    if (!b->root) {
        ckpt_w32(w, b->id);
        ckpt_w32(w, b->depth);
        ckpt_w64(w, b->limit);
        ckpt_w8(w, b->destroyed);
    }
}

struct kobj *bank_ckpt_read(struct ckpt_r *r, bool apply) {
    if (ckpt_r8(r)) {
        return &root.obj;
    }
    uint32_t id = ckpt_r32(r), depth = ckpt_r32(r);
    uint64_t limit = ckpt_r64(r);
    bool destroyed = ckpt_r8(r);
    if (depth == 0 || depth > MAX_DEPTH) {
        ckpt_fail(r, "Speicherbank unsinnig tief");
        return NULL;
    }
    if (!apply) {
        return NULL;
    }
    struct bank *b = make(id, limit, depth);
    if (b == NULL) {
        ckpt_fail(r, "kein Speicher für eine Speicherbank");
        return NULL;
    }
    b->destroyed = destroyed;
    if (id >= next_id) {
        next_id = id + 1;
    }
    return &b->obj;
}

/* Wer zahlt für wen: nach der Objekttabelle (die Bänke und alles andere gibt es dann schon) */
void bank_ckpt_save(struct ckpt_w *w, struct kobj *const *objs, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        struct bank_charge *c = bank_charge_of(objs[i]);
        if (c != NULL && c->bank != NULL) {
            ckpt_w32(w, i + 1);
            ckpt_wobj(w, c->bank);
            ckpt_w64(w, c->bytes);
        }
    }
    ckpt_w32(w, 0);
}

void bank_ckpt_load(struct ckpt_r *r, struct kobj *const *objs, uint32_t n) {
    for (;;) {
        uint32_t idx = ckpt_r32(r);
        if (idx == 0 || ckpt_failed(r)) {
            break;
        }
        struct kobj *bank = ckpt_robj(r);
        uint64_t bytes = ckpt_r64(r);
        if (idx > n || objs[idx - 1] == NULL || !bank_is(bank) || ckpt_failed(r)) {
            ckpt_fail(r, "Abrechnung unsinnig");
            break;
        }
        struct kobj *o = objs[idx - 1];
        struct bank_charge *c = bank_charge_of(o);
        if (c == NULL || c->bank != NULL || o == bank || bytes > B(bank)->limit) {
            ckpt_fail(r, "Abrechnung passt nicht zum Objekt");
            break;
        }
        // Wohin beim Zerstören? Das hängt vom Objekt ab — wie beim Anlegen
        struct kobj *o1 = o->type == KOBJ_CHANNEL ? chan_tx_of(o) : NULL;
        *c = (struct bank_charge){ .obj = { o->type == KOBJ_TASK ? NULL : o, o1 },
                                   .task = o->type == KOBJ_TASK ? o->data : NULL };
        attach(c, bank, bytes);
    }
}

void bank_ckpt_abort(struct kobj *const *objs, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (objs[i] != NULL) {
            struct bank_charge *c = bank_charge_of(objs[i]);
            if (c != NULL) {
                bank_uncharge(c);
            }
        }
    }
}
