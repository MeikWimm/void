#include "cap.h"
#include "kstring.h"
#include "trace.h"

static struct kobj console_obj = { .type = KOBJ_CONSOLE, .refs = 1, .name = "Konsole" };
static struct kobj clock_obj   = { .type = KOBJ_CLOCK,   .refs = 1, .name = "Uhr" };

void kobj_get(struct kobj *o) {
    o->refs++;
}

void kobj_put(struct kobj *o) {
    if (o->refs == 0) {
        return;     // darf nicht passieren — lieber nichts tun als doppelt freigeben
    }
    if (--o->refs == 0 && o->release != NULL) {
        o->release(o);
    }
}

struct kobj *kobj_console(void) { return &console_obj; }
struct kobj *kobj_clock(void)   { return &clock_obj; }

const char *kobj_type_name(enum kobj_type t) {
    switch (t) {
    case KOBJ_CONSOLE: return "Konsole";
    case KOBJ_CLOCK:   return "Uhr";
    case KOBJ_CATALOG: return "Katalog";
    case KOBJ_PROGRAM: return "Programm";
    case KOBJ_TASK:    return "Task";
    case KOBJ_CHANNEL: return "Kanal";
    case KOBJ_INTERRUPT: return "Unterbrechung";
    case KOBJ_TASKLIST: return "Taskliste";
    default:           return "?";
    }
}

#define GEN_MASK ((1ull << 56) - 1)     // 2^56 Schließvorgänge auf einem Platz: unerreichbar

static cap_handle encode(uint32_t slot, uint64_t gen) {
    return ((gen & GEN_MASK) << 8) | slot;
}

bool cap_grant(struct cap_table *t, uint32_t slot, struct kobj *o, uint32_t rights) {
    if (slot >= CAP_SLOTS || t->e[slot].obj != NULL || o == NULL) {
        return false;
    }
    t->e[slot].obj = o;
    t->e[slot].rights = rights & CAP_R_ALL;
    kobj_get(o);
    return true;
}

cap_handle cap_install(struct cap_table *t, struct kobj *o, uint32_t rights) {
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        if (t->e[s].obj == NULL) {
            cap_grant(t, s, o, rights);
            return encode(s, t->e[s].gen);
        }
    }
    return CAP_HANDLE_NONE;
}

cap_handle cap_from_slot(const struct cap_table *t, uint32_t slot) {
    if (slot >= CAP_SLOTS || t->e[slot].obj == NULL) {
        return CAP_HANDLE_NONE;
    }
    return encode(slot, t->e[slot].gen);
}

const char CAP_ERR_EMPTY[] = "Handle ist leer";

const char *cap_lookup(const struct cap_table *t, cap_handle h, uint32_t need, struct cap_entry **out) {
    uint64_t slot = h & 0xFF;
    if (h == CAP_HANDLE_NONE || slot >= CAP_SLOTS) {
        return CAP_ERR_EMPTY;
    }
    const struct cap_entry *e = &t->e[slot];
    if (e->obj == NULL || (h >> 8) != (e->gen & GEN_MASK)) {
        return "Handle ist geschlossen (oder der Platz wurde neu vergeben)";
    }
    if ((e->rights & need) != need) {
        return (need & CAP_R_WRITE) && !(e->rights & CAP_R_WRITE) ? "Handle hat kein Schreibrecht"
             : (need & CAP_R_READ) && !(e->rights & CAP_R_READ)   ? "Handle hat kein Leserecht"
             : "Handle hat nicht die nötigen Rechte";
    }
    *out = (struct cap_entry *)e;
    return NULL;
}

cap_handle cap_restrict(struct cap_table *t, cap_handle h, uint32_t mask, const char **err) {
    struct cap_entry *e;
    *err = cap_lookup(t, h, 0, &e);
    if (*err != NULL) {
        return CAP_HANDLE_NONE;
    }
    // Neue Rechte = alte UND Maske: man kann nur abgeben, nie dazubekommen.
    cap_handle n = cap_install(t, e->obj, e->rights & mask);
    if (n == CAP_HANDLE_NONE) {
        *err = "Handle-Tabelle ist voll";
    }
    return n;
}

const char *cap_drop(struct cap_table *t, cap_handle h) {
    struct cap_entry *e;
    const char *err = cap_lookup(t, h, 0, &e);
    if (err != NULL) {
        return err;
    }
    struct kobj *o = e->obj;
    e->obj = NULL;
    e->rights = 0;
    e->gen++;           // alte Kopien dieses Handle-Werts passen nicht mehr
    kobj_put(o);        // zuletzt: kann das Objekt freigeben
    return NULL;
}

void cap_table_clear(struct cap_table *t) {
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        if (t->e[s].obj != NULL) {
            struct kobj *o = t->e[s].obj;
            t->e[s].obj = NULL;
            t->e[s].rights = 0;
            t->e[s].gen++;
            kobj_put(o);
        }
    }
}

uint32_t cap_count(const struct cap_table *t) {
    uint32_t n = 0;
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        n += t->e[s].obj != NULL;
    }
    return n;
}
