#include "hlist.h"
#include "chan.h"
#include "bank.h"
#include "ckpt.h"
#include "heap.h"
#include "kstring.h"
#include "trace.h"

/*
 * Handle-Listen (hlist.h). Jeder Platz ist ein cap_ref — dasselbe, was eine Nachricht
 * unterwegs hält: Objekt, Rechte, Widerrufer, mit je einem Verweis. Der Widerruf sucht alle
 * Listen ab (sie hängen in einer Liste aller Listen), die Sicherung schreibt sie Platz für Platz.
 *
 * Ein abgeschnittener Platz (widerrufen) merkt sich das: hget liefert dann einen Grabstein
 * ("Handle wurde widerrufen") statt eines leeren Handles — wie take bei einer Nachricht.
 */

struct slot {
    struct cap_ref r;
    bool           cut;         // widerrufen (r ist leer)
};

struct hlist {
    struct kobj   obj;
    uint32_t      n, id;
    uint32_t      ckpt_idx;     // Nummer in der Sicherung
    struct hlist *prev, *next;  // alle Listen: Widerruf und Sicherung
    struct bank_charge ch;      // Etappe 17: aus der Bank dessen bezahlt, der sie angelegt hat
    struct slot   s[];
};

static struct hlist *all;

/* Zähler "liegt in einer Liste" am Objekt: die Verklemmungs-Suche fragt oft, ob irgendeine Liste
   ein Handle auf o hält — so muss sie nur suchen, wenn es überhaupt eins gibt */
static void listed(const struct cap_ref *r, int d) {
    if (r->obj != NULL) {
        r->obj->listed += (uint32_t)d;
    }
}

static void slot_release(struct slot *s) {
    listed(&s->r, -1);
    cap_ref_release(&s->r);
}
static struct hlist_stats st;
static uint32_t next_id = 1;

static void unlink(struct hlist *l) {
    if (l->prev != NULL) l->prev->next = l->next;
    else all = l->next;
    if (l->next != NULL) l->next->prev = l->prev;
    st.alive--;
    st.slots -= l->n;
    st.freed++;
}

static void release(struct kobj *o) {
    struct hlist *l = o->data;
    TRACE(TC_VM, "Handle-Liste %lu freigegeben", (uint64_t)l->id);
    bank_uncharge(&l->ch);
    unlink(l);
    // Erst aushängen, dann die Verweise abgeben: ein put kann weitere Objekte freigeben
    for (uint32_t i = 0; i < l->n; i++) {
        slot_release(&l->s[i]);
    }
    kfree(l);
}

static struct hlist *make(uint32_t n, uint32_t id) {
    struct hlist *l = kzalloc(sizeof *l + n * sizeof(struct slot));
    if (l == NULL) {
        return NULL;
    }
    l->obj = (struct kobj){ .type = KOBJ_HLIST, .refs = 0, .name = "Handle-Liste", .release = release, .data = l };
    l->n = n;
    l->id = id;
    l->next = all;
    if (all != NULL) all->prev = l;
    all = l;
    st.alive++;
    st.slots += n;
    return l;
}

struct kobj *hlist_create(uint32_t n) {
    if (n == 0 || n > HLIST_MAX || st.slots + n > HLIST_TOTAL) {
        return NULL;
    }
    struct hlist *l = make(n, next_id++);
    if (l == NULL) {
        return NULL;
    }
    st.created++;
    TRACE(TC_VM, "Handle-Liste %lu angelegt: %lu Plätze", (uint64_t)l->id, (uint64_t)n);
    return &l->obj;
}

cap_handle hlist_new(struct vm_task *t, uint64_t n, const char **err) {
    if (n == 0 || n > HLIST_MAX) {
        *err = "list.new: eine Liste hat 1 bis 256 Plätze";
        return CAP_HANDLE_NONE;
    }
    // Woran der Aufrufer nichts kann, ist kein Abbruch, sondern ein leeres Handle (wie open/spawn)
    *err = NULL;
    if (st.slots + n > HLIST_TOTAL) {
        ksnprintf(t->last_err, sizeof t->last_err, "list.new: alle Handle-Listen zusammen haben schon %u Plätze",
                  (unsigned)st.slots);
        return CAP_HANDLE_NONE;
    }
    struct kobj *o = hlist_create((uint32_t)n);
    if (o == NULL) {
        ksnprintf(t->last_err, sizeof t->last_err, "list.new: kein Speicher");
        return CAP_HANDLE_NONE;
    }
    struct kobj *bank = bank_of(t);
    uint64_t bytes = sizeof(struct hlist) + n * sizeof(struct slot);
    if (!bank_charge(&((struct hlist *)o->data)->ch, bank, bytes, o, NULL, NULL)) {
        ksnprintf(t->last_err, sizeof t->last_err, "list.new: %s", bank_full_reason(bank, bytes));
        kobj_get(o);
        kobj_put(o);
        return CAP_HANDLE_NONE;
    }
    cap_handle h = cap_install(&t->caps, o, CAP_R_ALL);
    if (h == CAP_HANDLE_NONE) {
        kobj_get(o);
        kobj_put(o);            // niemand hält sie: gleich wieder weg
        ksnprintf(t->last_err, sizeof t->last_err, "list.new: Handle-Tabelle ist voll");
        return CAP_HANDLE_NONE;
    }
    t->last_err[0] = '\0';
    return h;
}

static const char *find_list(struct cap_table *t, cap_handle l, uint32_t need, struct hlist **out) {
    struct cap_entry *e;
    const char *err = cap_lookup(t, l, need, &e);
    if (err != NULL) {
        return err;
    }
    if (e->obj->type != KOBJ_HLIST) {
        return "das ist keine Handle-Liste";
    }
    *out = e->obj->data;
    return NULL;
}

const char *hlist_put_tab(struct cap_table *t, cap_handle l, uint64_t i, cap_handle h) {
    struct hlist *li;
    const char *err = find_list(t, l, CAP_R_WRITE, &li);
    if (err != NULL) {
        return err;
    }
    if (i >= li->n) {
        return "list.put: diesen Platz gibt es in der Liste nicht";
    }
    struct cap_ref neu = { 0 };
    bool cut = false;
    struct cap_entry *e = NULL;
    if (h != CAP_HANDLE_NONE) {
        err = cap_lookup(t, h, 0, &e);
    }
    if (h != CAP_HANDLE_NONE && err == CAP_ERR_REVOKED) {
        // Etappe 18: ein Grabstein bleibt ein Grabstein (hget liefert ihn wieder). Sonst konnte, wer
        // einem Dienst ein Handle gibt und es gleich widerruft, den Dienst mitten im hput abbrechen lassen
        cut = true;
    } else if (h != CAP_HANDLE_NONE) {
        if (err != NULL) {
            return err;
        }
        if ((e->rights & CAP_R_TRANSFER) == 0) {
            return "list.put: das Handle darf nicht weitergegeben werden (Recht fehlt)";
        }
        if (e->obj->type == KOBJ_HLIST) {
            return "list.put: Listen dürfen keine Listen enthalten (keine Kreise)";
        }
        if (e->obj->type == KOBJ_CHANNEL && chan_rx_of(e->obj) == e->obj) {
            return "list.put: Empfangsenden dürfen nicht in Listen (nur per spawn weitergeben)";
        }
        cap_ref_from(&neu, e);
    }
    struct slot old = li->s[i];
    li->s[i].r = neu;
    li->s[i].cut = cut;
    listed(&neu, +1);
    st.puts++;
    slot_release(&old);         // zuletzt: kann Objekte freigeben (nie die Liste — wir halten sie)
    return NULL;
}

/* Kopie aus Platz i in die Tabelle t; die Liste ist schon nachgeschlagen (mit Leserecht) */
static const char *get(struct cap_table *t, struct hlist *li, uint64_t i, cap_handle *out) {
    if (i >= li->n) {
        return "list.get: diesen Platz gibt es in der Liste nicht";
    }
    const struct slot *s = &li->s[i];
    st.gets++;
    if (s->r.obj == NULL && !s->cut) {
        *out = CAP_HANDLE_NONE;         // leerer Platz: das leere Handle (kein Fehler)
        return NULL;
    }
    // Kopie mit eigenen Verweisen; ein widerrufener Platz wird zum Grabstein in der Tabelle
    struct cap_ref c = s->r;
    if (c.obj != NULL) {
        kobj_get(c.obj);
        for (uint8_t k = 0; k < c.nvia; k++) {
            kobj_get(c.via[k]);
        }
    }
    *out = cap_install_ref(t, &c, 0);
    if (*out == CAP_HANDLE_NONE) {
        cap_ref_release(&c);
        return "list.get: Handle-Tabelle ist voll";
    }
    return NULL;
}

const char *hlist_get_tab(struct cap_table *t, cap_handle l, uint64_t i, cap_handle *out) {
    struct hlist *li;
    const char *err = find_list(t, l, CAP_R_READ, &li);
    return err != NULL ? err : get(t, li, i, out);
}

const char *hlist_put(struct vm_task *t, cap_handle l, uint64_t i, cap_handle h) {
    return hlist_put_tab(&t->caps, l, i, h);
}

const char *hlist_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       uint64_t *out) {
    (void)t;
    (void)a;
    if (op == 0 && n == 0) {            // len()
        *out = ((struct hlist *)e->obj->data)->n;
        return NULL;
    }
    return "Handle-Liste kennt diese Operation nicht";
}

const char *hlist_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out) {
    if (op == 0 && n == 1) {            // get(i) — vm.c hat das Leserecht schon geprüft
        return get(&t->caps, e->obj->data, a[0], out);
    }
    return "Handle-Liste kennt diese Operation nicht";
}

uint32_t hlist_revoke_sweep(const struct cap_cut *w, struct cap_drops *d) {
    uint32_t n = 0;
    for (struct hlist *l = all; l != NULL; l = l->next) {
        for (uint32_t i = 0; i < l->n; i++) {
            struct kobj *o = l->s[i].r.obj;
            if (cap_ref_cut(&l->s[i].r, w, d)) {
                o->listed--;
                l->s[i].cut = true;
                n++;
            }
        }
    }
    st.cut += n;
    return n;
}

bool hlist_carries(const struct kobj *list, const struct kobj *o, uint32_t need) {
    const struct hlist *l = list->data;
    for (uint32_t i = 0; i < l->n; i++) {
        if (l->s[i].r.obj == o && (l->s[i].r.rights & need) == need) {
            return true;
        }
    }
    return false;
}

bool hlist_any_ref(const struct kobj *o, bool (*ok)(const struct cap_ref *r, const void *ctx), const void *ctx) {
    if (o == NULL || o->listed == 0) {
        return false;
    }
    for (const struct hlist *l = all; l != NULL; l = l->next) {
        for (uint32_t i = 0; i < l->n; i++) {
            if (l->s[i].r.obj == o && ok(&l->s[i].r, ctx)) {
                return true;
            }
        }
    }
    return false;
}

struct bank_charge *hlist_charge(struct kobj *o) {
    return &((struct hlist *)o->data)->ch;
}

const struct hlist_stats *hlist_stats(void) {
    return &st;
}

/* ===== Etappe 15: sichern und laden ========================================== */

static uint32_t nsaved;

void hlist_ckpt_collect(struct ckpt_w *w) {
    uint32_t k = 0;
    for (struct hlist *l = all; l != NULL; l = l->next) {
        l->ckpt_idx = k++;
        ckpt_collect(w, &l->obj);
        for (uint32_t i = 0; i < l->n; i++) {
            ckpt_collect_ref(w, &l->s[i].r);
        }
    }
    nsaved = k;
}

uint32_t hlist_ckpt_count(void) {
    return nsaved;
}

void hlist_ckpt_ident(const struct kobj *o, uint32_t *idx, uint32_t *n) {
    const struct hlist *l = o->data;
    *idx = l->ckpt_idx;
    *n = l->n;
}

void hlist_ckpt_save(struct ckpt_w *w) {
    ckpt_w32(w, next_id);
    for (struct hlist *l = all; l != NULL; l = l->next) {
        ckpt_w32(w, l->id);
        ckpt_w32(w, l->n);
        for (uint32_t i = 0; i < l->n; i++) {
            ckpt_w8(w, l->s[i].cut);
            ckpt_wref(w, &l->s[i].r);
        }
    }
}

static struct hlist **loading;
static uint32_t nloading;

void hlist_ckpt_begin(struct ckpt_r *r, uint32_t count) {
    nloading = count;
    loading = kzalloc(sizeof(struct hlist *) * (count ? count : 1));
    if (loading == NULL) {
        nloading = 0;
        ckpt_fail(r, "kein Speicher für Handle-Listen");
    }
}

struct kobj *hlist_ckpt_obj(struct ckpt_r *r, uint32_t idx, uint32_t n) {
    if (loading == NULL || idx >= nloading || loading[idx] != NULL || n == 0 || n > HLIST_MAX) {
        ckpt_fail(r, "Handle-Liste unsinnig");
        return NULL;
    }
    if (st.slots + n > HLIST_TOTAL) {
        ckpt_fail(r, "zu viele Plätze in Handle-Listen");
        return NULL;
    }
    loading[idx] = make(n, 0);
    st.created++;
    if (loading[idx] == NULL) {
        ckpt_fail(r, "kein Speicher für Handle-Listen");
        return NULL;
    }
    return &loading[idx]->obj;
}

void hlist_ckpt_load(struct ckpt_r *r) {
    uint32_t next = ckpt_r32(r);
    // Gesichert wurde in der Reihenfolge der Nummern (ckpt_idx), also auch so laden
    for (uint32_t k = 0; k < nloading && !ckpt_failed(r); k++) {
        struct hlist *l = loading[k];
        uint32_t id = ckpt_r32(r), n = ckpt_r32(r);
        if (l == NULL || n != l->n) {
            ckpt_fail(r, "Handle-Liste passt nicht zur Objekttabelle");
            return;
        }
        l->id = id;
        for (uint32_t i = 0; i < n && !ckpt_failed(r); i++) {
            l->s[i].cut = ckpt_r8(r);
            ckpt_rref(r, &l->s[i].r);
            listed(&l->s[i].r, +1);
            const struct kobj *o = l->s[i].r.obj;
            if (o != NULL && (o->type == KOBJ_HLIST || (o->type == KOBJ_CHANNEL && chan_rx_of(o) == o))) {
                ckpt_fail(r, "Liste oder Empfangsende in einer Handle-Liste");     // keine Kreise
            }
            if (o != NULL && l->s[i].cut) {
                ckpt_fail(r, "widerrufener Platz mit Handle");
            }
        }
    }
    if (!ckpt_failed(r) && next > next_id) {
        next_id = next;
    }
}

void hlist_ckpt_disarm(void) {
    for (uint32_t k = 0; loading != NULL && k < nloading; k++) {
        if (loading[k] != NULL) {
            loading[k]->obj.release = NULL;
        }
    }
}

void hlist_ckpt_release(void) {
    for (uint32_t k = 0; loading != NULL && k < nloading; k++) {
        struct hlist *l = loading[k];
        for (uint32_t i = 0; l != NULL && i < l->n; i++) {
            slot_release(&l->s[i]);
        }
    }
}

void hlist_ckpt_end(bool ok) {
    for (uint32_t k = 0; loading != NULL && k < nloading; k++) {
        struct hlist *l = loading[k];
        if (l == NULL) {
            continue;
        }
        if (!ok) {
            unlink(l);
            st.freed--;             // nie wirklich da gewesen
            st.created--;
            kfree(l);
        } else if (l->obj.refs == 0) {
            kobj_get(&l->obj);      // hält niemand (sollte nicht vorkommen): gleich freigeben
            kobj_put(&l->obj);
        }
    }
    kfree(loading);
    loading = NULL;
    nloading = 0;
}
