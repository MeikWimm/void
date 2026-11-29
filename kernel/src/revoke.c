#include "revoke.h"
#include "chan.h"
#include "event.h"
#include "heap.h"
#include "hlist.h"
#include "bank.h"
#include "task.h"
#include "trace.h"

/*
 * Widerruf (revoke.h). Statt bei jedem Zugriff eine Kette von Weiterleitungen
 * abzulaufen (so macht es E mit einem echten Caretaker-Objekt), merkt sich hier
 * jedes Handle, an welchen Widerrufern es hängt. Beim Umlegen sucht der Kernel
 * EINMAL alles ab, was Handles halten kann — Tabellen aller Tasks, wartende
 * Nachrichten aller Kanäle, notify-Bindungen, Handle-Listen — und schneidet ab, was an diesem
 * Widerrufer hängt. Danach kostet ein Zugriff nichts extra.
 *
 * Abgeschnittene Verweise werden erst gesammelt und dann abgegeben: kobj_put
 * kann einen Kanal freigeben, dessen Liste gerade durchlaufen wird.
 */

struct revoker {
    struct kobj obj;
    bool        revoked;
    uint32_t    id;
    struct bank_charge ch;      // Etappe 17: aus der Bank dessen bezahlt, der ihn angelegt hat
};

static struct revoke_stats st;
static uint32_t next_id = 1;

static void revoker_release(struct kobj *o) {
    bank_uncharge(&((struct revoker *)o->data)->ch);
    kfree(o->data);
}

struct bank_charge *revoker_charge(struct kobj *o) {
    return &((struct revoker *)o->data)->ch;
}

struct kobj *revoker_create(void) {
    struct revoker *r = kzalloc(sizeof *r);
    if (r == NULL) {
        return NULL;
    }
    r->obj = (struct kobj){ .type = KOBJ_REVOKER, .refs = 0, .name = "Widerrufer", .release = revoker_release,
                            .data = r };
    r->id = next_id++;
    st.created++;
    TRACE(TC_VM, "Widerrufer %lu angelegt", (uint64_t)r->id);
    return &r->obj;
}

uint32_t revoker_id(const struct kobj *w) {
    return ((const struct revoker *)w->data)->id;
}

cap_handle revoke_new(struct vm_task *t, const char **err) {
    struct kobj *w = revoker_create();
    if (w == NULL) {
        *err = "cap.revoker: kein Speicher";
        return CAP_HANDLE_NONE;
    }
    struct kobj *bank = bank_of(t);
    if (!bank_charge(revoker_charge(w), bank, sizeof(struct revoker), w, NULL, NULL)) {
        ksnprintf(t->last_err, sizeof t->last_err, "cap.revoker: %s", bank_full_reason(bank, sizeof(struct revoker)));
        kfree(w->data);
        *err = NULL;            // Etappe 17: Bank voll ist kein Programmierfehler — leeres Handle
        return CAP_HANDLE_NONE;
    }
    cap_handle h = cap_install(&t->caps, w, CAP_R_ALL);
    if (h == CAP_HANDLE_NONE) {
        bank_uncharge(revoker_charge(w));
        kfree(w->data);
        *err = "cap.revoker: Handle-Tabelle ist voll";
        return h;
    }
    t->last_err[0] = '\0';
    return h;
}

const char *revoke_wrap(struct vm_task *t, cap_handle h, cap_handle w, cap_handle *out) {
    struct cap_entry *we;
    const char *err = cap_lookup(&t->caps, w, CAP_R_READ, &we);
    if (err != NULL) {
        return err;
    }
    if (we->obj->type != KOBJ_REVOKER) {
        return "cap.wrap: das zweite Handle ist kein Widerrufer";
    }
    if (((struct revoker *)we->obj->data)->revoked) {
        return "cap.wrap: dieser Widerrufer ist schon umgelegt";
    }
    *out = cap_wrap(&t->caps, h, we->obj, &err);
    return err;
}

/* Alles absuchen, was Handles halten kann, und abschneiden, was c trifft (Widerruf: an w hängend;
   Etappe 17: Handles auf ein Objekt einer zerstörten Speicherbank). Rückgabe: abgeschnittene Handles */
uint32_t revoke_cut(const struct cap_cut *c, struct cap_table *extra) {
    static struct cap_drops d;
    uint32_t cut = 0, passes = 0;
    do {
        d.n = 0;
        d.full = false;
        cut += task_revoke_sweep(c, &d);
        cut += chan_revoke_sweep(c, &d);
        cut += event_revoke_sweep(c, &d);
        cut += hlist_revoke_sweep(c, &d);       // Etappe 16: Handle-Listen
        if (extra != NULL) {
            for (uint32_t s = 0; s < CAP_SLOTS; s++) {
                cut += cap_entry_cut(&extra->e[s], c, &d);
            }
        }
        // static: kobj_put ruft nie revoke_cut auf, d wird also nicht verschachtelt benutzt
        for (uint32_t i = 0; i < d.n; i++) {
            kobj_put(d.o[i]);
        }
        passes++;
    } while (d.full);
    st.passes += passes;
    task_changed();         // Wartende können jetzt anders dastehen (Kanal ohne Sender ...)
    return cut;
}

uint32_t revoke_now(struct kobj *w, struct cap_table *extra) {
    struct revoker *r = w->data;
    if (r->revoked) {
        return 0;
    }
    r->revoked = true;
    kobj_get(w);            // während des Absuchens nicht freigeben (ein Handle kann an sich selbst hängen)
    uint64_t passes0 = st.passes;
    struct cap_cut c = { .via = w };
    uint32_t cut = revoke_cut(&c, extra);
    st.revoked++;
    st.cut += cut;
    TRACE(TC_VM, "Widerrufer %lu umgelegt: %lu Handle(s) abgeschnitten (%lu Durchlauf/Durchläufe)",
          (uint64_t)r->id, (uint64_t)cut, st.passes - passes0);
    kobj_put(w);
    return cut;
}

const char *revoke_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out) {
    (void)a;
    struct kobj *w = e->obj;
    struct revoker *r = w->data;
    if (op == 0 && n == 0) {            // revoke()
        bool was = r->revoked;
        struct cap_table *extra = t->owner == NULL ? &t->caps : NULL;   // Startprogramm: kein Task
        revoke_now(w, extra);           // e kann danach selbst ein Grabstein sein: nicht mehr anfassen
        *out = !was;
        return NULL;
    }
    if (op == 1 && n == 0) {            // revoked()
        *out = r->revoked;
        return NULL;
    }
    return "Widerrufer kennt diese Operation nicht";
}

const struct revoke_stats *revoke_stats(void) {
    return &st;
}

/* ===== Etappe 15: Widerrufer sichern und laden ============================== */

bool revoker_is_revoked(const struct kobj *w) {
    return ((const struct revoker *)w->data)->revoked;
}

struct kobj *revoker_ckpt_make(uint32_t id, bool revoked) {
    struct revoker *r = kzalloc(sizeof *r);
    if (r == NULL) {
        return NULL;
    }
    r->obj = (struct kobj){ .type = KOBJ_REVOKER, .refs = 0, .name = "Widerrufer", .release = revoker_release,
                            .data = r };
    r->id = id;
    r->revoked = revoked;
    return &r->obj;
}

uint32_t revoker_next_id(void) {
    return next_id;
}

void revoker_set_next_id(uint32_t id) {
    if (id > next_id) {
        next_id = id;
    }
}
