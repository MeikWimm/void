#include "disk.h"
#include "blk.h"
#include "cpu.h"
#include "heap.h"
#include "kprintf.h"
#include "kstring.h"
#include "trace.h"

/* Ein Platten-Objekt: Gerät + Ausschnitt. Die ganze Platte ist der Ausschnitt 0..Größe. */
struct disk_view {
    struct kobj       obj;
    struct blk_dev   *dev;
    uint32_t          devno;
    uint64_t          first, count;
    bool              root;         // die ganze Platte (statisch, lebt immer)
};

static struct disk_view roots[BLK_MAX];
static uint32_t nroots;
static uint32_t live_views;

void disk_init(void) {
    nroots = 0;
    for (uint32_t i = 0; i < blk_count() && i < BLK_MAX; i++) {
        struct disk_view *v = &roots[i];
        v->dev = blk_get(i);
        v->devno = i;
        v->first = 0;
        v->count = blk_sectors(v->dev);
        v->root = true;
        v->obj = (struct kobj){ .type = KOBJ_DISK, .refs = 1, .name = "Platte", .data = v };
        nroots++;
    }
}

struct kobj *kobj_disk(uint32_t i) {
    return i < nroots ? &roots[i].obj : NULL;
}

uint32_t disk_views(void) {
    return live_views;
}

void disk_view_info(const struct kobj *o, uint64_t *first, uint64_t *count, uint32_t *dev) {
    const struct disk_view *v = o->data;
    *first = v->first;
    *count = v->count;
    *dev = v->devno;
}

/* Ein Ausschnitt verweist auf nichts außer dem Gerät (das immer lebt) — auch ein Ausschnitt vom
   Ausschnitt nicht auf seinen Vorgänger: sonst würde eine Kette aus tausend slice-Aufrufen beim
   Freigeben tausendfach rekursiv freigeben und den Kernel-Stack sprengen (Fund aus dem Review). */
static void view_release(struct kobj *o) {
    live_views--;
    kfree(o->data);
}

bool disk_wakeable(const struct vm_task *t) {
    struct blk_dev *d = t->disk_dev;
    if (d == NULL) {
        return true;
    }
    return t->disk_slot >= 0 ? blk_done(d, t->disk_slot) : blk_slot_available(d, t);
}

/* read/write: der Task gibt den Auftrag ab und schläft; die Anweisung läuft nach dem Aufwachen noch
   einmal — dann holt sie das Ergebnis ab (wie sleep). */
static const char *rw(struct vm_task *t, struct disk_view *v, bool write, const uint64_t *a, uint64_t *out) {
    if (t->block == BLOCK_DISK && t->disk_slot >= 0) {
        // Zweiter Durchlauf: ist der Auftrag fertig?
        struct blk_dev *d = t->disk_dev;
        if (!blk_done(d, t->disk_slot)) {
            return VM_WOULD_BLOCK;
        }
        uint32_t k = t->disk_n;
        bool ok = blk_finish(d, t->disk_slot, write ? NULL : t->mem + a[1], k);
        t->disk_slot = -1;
        t->disk_dev = NULL;
        t->block = BLOCK_NONE;
        *out = ok ? k : (uint64_t)-2;
        return NULL;
    }
    if ((int64_t)a[2] < 0) {
        return write ? "write: Anzahl der Sektoren ist negativ" : "read: Anzahl der Sektoren ist negativ";
    }
    if (a[0] >= v->count) {
        t->block = BLOCK_NONE;
        *out = (uint64_t)-1;            // außerhalb des Ausschnitts: kein Abbruch, das Programm entscheidet
        return NULL;
    }
    uint64_t k = a[2] < BLK_SLOT_SECTORS ? a[2] : BLK_SLOT_SECTORS;
    if (k > v->count - a[0]) {
        k = v->count - a[0];            // nur bis zum Ende des Ausschnitts
    }
    if (!vm_mem_range(t, a[1], k * DISK_SECTOR)) {
        return write ? "write: Puffer liegt außerhalb des Programmspeichers"
                     : "read: Puffer liegt außerhalb des Programmspeichers";
    }
    if (k == 0) {
        t->block = BLOCK_NONE;
        *out = 0;
        return NULL;
    }
    if (write && blk_readonly(v->dev)) {
        t->block = BLOCK_NONE;
        *out = (uint64_t)-2;            // Platte ist schreibgeschützt: wie ein Gerätefehler
        return NULL;
    }
    uint64_t sector = v->first + a[0];
    if (t->owner == NULL) {
        // Ohne Scheduler (Boot-Programm): aktiv warten
        bool ok = blk_rw_sync(v->dev, write, sector, (uint32_t)k, t->mem + a[1]);
        *out = ok ? k : (uint64_t)-2;
        return NULL;
    }
    int s = blk_submit(v->dev, write, sector, (uint32_t)k, write ? t->mem + a[1] : NULL, t);
    t->block = BLOCK_DISK;
    t->disk_dev = v->dev;
    t->disk_slot = (int8_t)s;           // -1: alle Plätze belegt — warten, bis einer frei wird
    t->disk_n = (uint32_t)k;
    return VM_WOULD_BLOCK;
}

const char *disk_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out) {
    struct disk_view *v = e->obj->data;
    if (op == 0 && n == 0) {
        *out = v->count;
        return NULL;
    }
    if ((op == 1 || op == 2) && n == 3) {
        return rw(t, v, op == 2, a, out);
    }
    if (op == 3 && n == 0) {                // flush(): Schreibcache des Geräts leeren (Schreibrecht)
        // Selten und kurz: aktiv warten statt schlafen (der Kernel hat dafür einen eigenen Platz)
        *out = blk_flush_sync(v->dev) ? 0 : (uint64_t)-2;
        return NULL;
    }
    return "Platte kennt diese Operation nicht";
}

const char *disk_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out) {
    struct disk_view *v = e->obj->data;
    if (op == 0 && n == 2) {                // slice(erster, anzahl)
        if (a[0] > v->count || a[1] > v->count - a[0]) {
            return "slice: der Ausschnitt ragt über die Platte hinaus";
        }
        struct disk_view *s = kmalloc(sizeof *s);
        if (s == NULL) {
            return "slice: kein Speicher";
        }
        *s = (struct disk_view){ .dev = v->dev, .devno = v->devno, .first = v->first + a[0], .count = a[1] };
        s->obj = (struct kobj){ .type = KOBJ_DISK, .refs = 0, .name = "Platte (Ausschnitt)",
                                .release = view_release, .data = s };
        live_views++;
        // Gleiche Rechte, gleiche Widerrufer: ein Ausschnitt ist nicht mehr wert als das Ganze
        *out = cap_install_like(&t->caps, &s->obj, e->rights, e, 0);
        if (*out == CAP_HANDLE_NONE) {
            kobj_get(&s->obj);
            kobj_put(&s->obj);              // niemand hat ihn genommen: gleich wieder weg
            return "Handle-Tabelle ist voll";
        }
        TRACE(TC_DEV, "Platte: Ausschnitt ab Sektor %lu, %lu Sektoren", s->first, s->count);
        return NULL;
    }
    return "Platte kennt diese Operation nicht";
}

/* ===== Etappe 15: der Ausschnitt für Programme; sichern und laden ============ */

static struct disk_view user_view;
static bool have_user;

/* Die Vorführung beim Start (programs/platte.vl) bekommt die letzten 16 Sektoren des Programmteils,
   die Shell den Rest — so schreibt die Vorführung nie in etwas, das einer gesicherten Welt gehört. */
#define DEMO_SECTORS 16
static struct disk_view demo_view;
static bool have_demo;

void disk_set_user(uint64_t first, uint64_t count) {
    if (nroots == 0) {
        return;
    }
    uint64_t demo = count >= 4 * DEMO_SECTORS ? DEMO_SECTORS : 0;
    user_view = (struct disk_view){ .dev = roots[0].dev, .devno = 0, .first = first, .count = count - demo };
    user_view.obj = (struct kobj){ .type = KOBJ_DISK, .refs = 1, .name = "Platte", .data = &user_view };
    have_user = true;
    have_demo = demo != 0;
    if (have_demo) {
        demo_view = (struct disk_view){ .dev = roots[0].dev, .devno = 0, .first = first + count - demo, .count = demo };
        demo_view.obj = (struct kobj){ .type = KOBJ_DISK, .refs = 1, .name = "Platte (Vorführung)",
                                       .data = &demo_view };
    }
}

struct kobj *kobj_disk_user(void) {
    return have_user ? &user_view.obj : kobj_disk(0);
}

struct kobj *kobj_disk_demo(void) {
    return have_demo ? &demo_view.obj : kobj_disk_user();
}

void disk_ckpt_info(const struct kobj *o, uint8_t *kind, uint32_t *dev, uint64_t *first, uint64_t *count) {
    const struct disk_view *v = o->data;
    *kind = v->root ? 0 : v == &user_view ? 1 : v == &demo_view ? 3 : 2;
    *dev = v->devno;
    *first = v->first;
    *count = v->count;
}

struct kobj *disk_ckpt_make(uint8_t kind, uint32_t dev, uint64_t first, uint64_t count) {
    if (dev >= nroots) {
        return NULL;                    // die Platte ist weg
    }
    if (kind == 0) {
        return &roots[dev].obj;
    }
    if (kind == 3) {
        return NULL;                    // die Vorführung gehört nie zu einer gesicherten Welt
    }
    if (kind == 1) {
        // Der Ausschnitt für Programme: nur, wenn die Platte noch genauso aufgeteilt ist
        return have_user && dev == 0 && user_view.first == first && user_view.count == count ? &user_view.obj : NULL;
    }
    // Ein Ausschnitt liegt immer im Teil für Programme — nie in den Sicherungen
    uint64_t limit = have_user && dev == 0 ? user_view.first + user_view.count : roots[dev].count;
    if (first > limit || count > limit - first) {
        return NULL;
    }
    struct disk_view *s = kmalloc(sizeof *s);
    if (s == NULL) {
        return NULL;
    }
    *s = (struct disk_view){ .dev = roots[dev].dev, .devno = dev, .first = first, .count = count };
    s->obj = (struct kobj){ .type = KOBJ_DISK, .refs = 0, .name = "Platte (Ausschnitt)", .release = view_release,
                            .data = s };
    live_views++;
    return &s->obj;
}

uint32_t disk_dev_index(const void *d) {
    for (uint32_t i = 0; i < nroots; i++) {
        if (roots[i].dev == d) {
            return i;
        }
    }
    return UINT32_MAX;
}

void *disk_dev_by_index(uint32_t i) {
    return i < nroots ? roots[i].dev : NULL;
}
