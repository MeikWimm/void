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
    case KOBJ_REVOKER: return "Widerrufer";
    case KOBJ_DISK:    return "Platte";
    case KOBJ_CHECKPOINT: return "Sicherung";
    case KOBJ_HLIST:   return "Handle-Liste";
    case KOBJ_BANK:    return "Speicherbank";
    case KOBJ_NIC:     return "Netzkarte";
    case KOBJ_CANVAS:  return "Leinwand";
    case KOBJ_SCREEN:  return "Bildschirm";
    case KOBJ_POINTER: return "Zeiger";
    case KOBJ_KEYBOARD: return "Tastatur";
    default:           return "?";
    }
}

#define GEN_MASK ((1ull << 56) - 1)     // 2^56 Schließvorgänge auf einem Platz: unerreichbar

static cap_handle encode(uint32_t slot, uint64_t gen) {
    return ((gen & GEN_MASK) << 8) | slot;
}

/* Platz freimachen: Grabstein weg, neue Generation — alte Werte passen nicht mehr. */
static void reuse(struct cap_entry *e) {
    if (e->revoked) {
        e->revoked = false;
        e->gen++;
    }
}

static void fill(struct cap_entry *e, struct kobj *o, uint32_t rights, struct kobj *const *via, uint8_t nvia,
                 uint64_t badge) {
    reuse(e);
    e->obj = o;
    e->rights = rights & CAP_R_ALL;
    e->badge = badge;
    e->nvia = nvia;
    for (uint8_t i = 0; i < nvia; i++) {
        e->via[i] = via[i];
    }
}

static void get_all(struct kobj *o, struct kobj *const *via, uint8_t nvia) {
    kobj_get(o);
    for (uint8_t i = 0; i < nvia; i++) {
        kobj_get(via[i]);
    }
}

/* Freier Platz: zuerst ganz freie, dann Grabsteine (deren alter Wert meldet sonst "widerrufen").
   avoid: Plätze, die nicht in Frage kommen (Bit s = Platz s) — recv legt mehrere Handles an. */
static int free_slot_avoid(const struct cap_table *t, uint32_t avoid) {
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        if (t->e[s].obj == NULL && !t->e[s].revoked && !(avoid & (1u << s))) {
            return (int)s;
        }
    }
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        if (t->e[s].obj == NULL && !(avoid & (1u << s))) {
            return (int)s;
        }
    }
    return -1;
}

static int free_slot(const struct cap_table *t) {
    return free_slot_avoid(t, 0);
}

bool cap_grant(struct cap_table *t, uint32_t slot, struct kobj *o, uint32_t rights) {
    if (slot >= CAP_SLOTS || t->e[slot].obj != NULL || o == NULL) {
        return false;
    }
    fill(&t->e[slot], o, rights, NULL, 0, 0);
    kobj_get(o);
    return true;
}

bool cap_grant_copy(struct cap_table *t, uint32_t slot, const struct cap_entry *src) {
    if (slot >= CAP_SLOTS || t->e[slot].obj != NULL || src->obj == NULL) {
        return false;
    }
    fill(&t->e[slot], src->obj, src->rights, src->via, src->nvia, src->badge);
    get_all(src->obj, src->via, src->nvia);
    return true;
}

static cap_handle install(struct cap_table *t, struct kobj *o, uint32_t rights, struct kobj *const *via,
                          uint8_t nvia, uint64_t badge) {
    int s = free_slot(t);
    if (s < 0) {
        return CAP_HANDLE_NONE;
    }
    fill(&t->e[s], o, rights, via, nvia, badge);
    get_all(o, via, nvia);
    return encode((uint32_t)s, t->e[s].gen);
}

cap_handle cap_install(struct cap_table *t, struct kobj *o, uint32_t rights) {
    return install(t, o, rights, NULL, 0, 0);
}

cap_handle cap_install_like(struct cap_table *t, struct kobj *o, uint32_t rights, const struct cap_entry *like,
                            uint64_t badge) {
    return install(t, o, rights, like->via, like->nvia, badge);
}

cap_handle cap_from_slot(const struct cap_table *t, uint32_t slot) {
    // Ein Grabstein liefert seinen Wert: benutzt man ihn, heißt es "widerrufen"
    if (slot >= CAP_SLOTS || (t->e[slot].obj == NULL && !t->e[slot].revoked)) {
        return CAP_HANDLE_NONE;
    }
    return encode(slot, t->e[slot].gen);
}

const char CAP_ERR_EMPTY[] = "Handle ist leer";
const char CAP_ERR_REVOKED[] = "Handle wurde widerrufen";

const char *cap_lookup(const struct cap_table *t, cap_handle h, uint32_t need, struct cap_entry **out) {
    uint64_t slot = h & 0xFF;
    if (h == CAP_HANDLE_NONE || slot >= CAP_SLOTS) {
        return CAP_ERR_EMPTY;
    }
    const struct cap_entry *e = &t->e[slot];
    if (e->obj == NULL && e->revoked && (h >> 8) == (e->gen & GEN_MASK)) {
        return CAP_ERR_REVOKED;
    }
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
    // Die Kopie hängt an denselben Widerrufern — sonst wäre restrict ein Weg am Widerruf vorbei.
    // Etappe 18: und trägt dieselbe Marke (eine Kopie einer Schublade ist dieselbe Schublade)
    cap_handle n = install(t, e->obj, e->rights & mask, e->via, e->nvia, e->badge);
    if (n == CAP_HANDLE_NONE) {
        *err = "Handle-Tabelle ist voll";
    }
    return n;
}

cap_handle cap_wrap(struct cap_table *t, cap_handle h, struct kobj *w, const char **err) {
    struct cap_entry *e;
    *err = cap_lookup(t, h, 0, &e);
    if (*err != NULL) {
        return CAP_HANDLE_NONE;
    }
    struct kobj *via[CAP_VIA];
    uint8_t nvia = e->nvia;
    for (uint8_t i = 0; i < nvia; i++) {
        via[i] = e->via[i];
    }
    if (!cap_via_has((const struct kobj *const *)via, nvia, w)) {     // hängt es schon daran: nur kopieren
        if (nvia == CAP_VIA) {
            *err = "cap.wrap: das Handle hängt schon an 4 Widerrufern (mehr gibt es nicht)";
            return CAP_HANDLE_NONE;
        }
        via[nvia++] = w;
    }
    cap_handle n = install(t, e->obj, e->rights, via, nvia, e->badge);
    if (n == CAP_HANDLE_NONE) {
        *err = "Handle-Tabelle ist voll";
    }
    return n;
}

/* Eintrag leeren; die Verweise erst danach abgeben (kobj_put kann Objekte freigeben). */
static void clear(struct cap_entry *e) {
    struct kobj *o = e->obj, *via[CAP_VIA];
    uint8_t nvia = e->nvia;
    for (uint8_t i = 0; i < nvia; i++) {
        via[i] = e->via[i];
    }
    e->obj = NULL;
    e->rights = 0;
    e->nvia = 0;
    e->badge = 0;
    e->revoked = false;
    e->gen++;           // alte Kopien dieses Handle-Werts passen nicht mehr
    if (o != NULL) {
        kobj_put(o);
    }
    for (uint8_t i = 0; i < nvia; i++) {
        kobj_put(via[i]);
    }
}

const char *cap_drop(struct cap_table *t, cap_handle h) {
    struct cap_entry *e;
    const char *err = cap_lookup(t, h, 0, &e);
    if (err == CAP_ERR_REVOKED) {
        clear(&t->e[h & 0xFF]);     // widerrufen: nur noch den Grabstein wegräumen
        return NULL;
    }
    if (err != NULL) {
        return err;
    }
    clear(e);
    return NULL;
}

void cap_table_clear(struct cap_table *t) {
    for (uint32_t s = 0; s < CAP_SLOTS; s++) {
        if (t->e[s].obj != NULL || t->e[s].revoked) {
            clear(&t->e[s]);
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

/* ===== Etappe 13: Handles außerhalb der Tabelle, Widerruf ===== */

void cap_ref_from(struct cap_ref *r, const struct cap_entry *src) {
    r->obj = src->obj;
    r->rights = src->rights;
    r->nvia = src->nvia;
    r->badge = src->badge;
    for (uint8_t i = 0; i < src->nvia; i++) {
        r->via[i] = src->via[i];
    }
    get_all(src->obj, src->via, src->nvia);
}

cap_handle cap_install_ref(struct cap_table *t, struct cap_ref *r, uint32_t avoid) {
    int s = free_slot_avoid(t, avoid);
    if (s < 0) {
        return CAP_HANDLE_NONE;
    }
    struct cap_entry *e = &t->e[s];
    if (r->obj == NULL) {
        // Unterwegs widerrufen: der Empfänger bekommt einen Grabstein — benutzt er ihn, heißt es
        // "widerrufen" statt eines rätselhaften "leer"
        reuse(e);
        e->revoked = true;
        e->rights = 0;
        e->nvia = 0;
        e->badge = 0;
    } else {
        fill(e, r->obj, r->rights, r->via, r->nvia, r->badge);    // die Verweise gehen an das Handle über
    }
    *r = (struct cap_ref){ 0 };
    return encode((uint32_t)s, e->gen);
}

void cap_ref_release(struct cap_ref *r) {
    struct cap_ref c = *r;
    *r = (struct cap_ref){ 0 };
    if (c.obj != NULL) {
        kobj_put(c.obj);
    }
    for (uint8_t i = 0; i < c.nvia; i++) {
        kobj_put(c.via[i]);
    }
}

bool cap_via_has(const struct kobj *const *via, uint8_t nvia, const struct kobj *w) {
    for (uint8_t i = 0; i < nvia; i++) {
        if (via[i] == w) {
            return true;
        }
    }
    return false;
}

static bool collect(struct cap_drops *d, struct kobj *o, struct kobj *const *via, uint8_t nvia) {
    if (d->n + 1u + nvia > CAP_DROPS) {
        d->full = true;
        return false;
    }
    d->o[d->n++] = o;
    for (uint8_t i = 0; i < nvia; i++) {
        d->o[d->n++] = via[i];
    }
    return true;
}

static bool hits(const struct kobj *o, struct kobj *const *via, uint8_t nvia, const struct cap_cut *c) {
    if (o == NULL) {
        return false;
    }
    if (c->via != NULL && cap_via_has((const struct kobj *const *)via, nvia, c->via)) {
        return true;
    }
    return (c->obj[0] != NULL && o == c->obj[0]) || (c->obj[1] != NULL && o == c->obj[1]);
}

bool cap_entry_cut(struct cap_entry *e, const struct cap_cut *c, struct cap_drops *d) {
    if (!hits(e->obj, e->via, e->nvia, c)) {
        return false;
    }
    if (!collect(d, e->obj, e->via, e->nvia)) {
        return false;
    }
    e->obj = NULL;
    e->rights = 0;
    e->nvia = 0;
    e->badge = 0;
    e->revoked = true;      // Generation bleibt: der alte Wert meldet jetzt "widerrufen"
    return true;
}

bool cap_ref_cut(struct cap_ref *r, const struct cap_cut *c, struct cap_drops *d) {
    if (!hits(r->obj, r->via, r->nvia, c)) {
        return false;
    }
    if (!collect(d, r->obj, r->via, r->nvia)) {
        return false;
    }
    *r = (struct cap_ref){ 0 };
    return true;
}
