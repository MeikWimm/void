#include "event.h"
#include "ckpt.h"
#include "chan.h"
#include "kstring.h"
#include "gfx.h"
#include "task.h"
#include "trace.h"

/*
 * Ereignisse als Nachrichten (event.h). Der Kernel hält für jede Bindung einen
 * Verweis auf das Sendeende — so bleibt der Kanal "beschickbar", auch wenn das
 * Programm sein eigenes Sendeende schließt.
 */

static struct kobj interrupt_obj = { .type = KOBJ_INTERRUPT, .refs = 1, .name = "Unterbrechung" };

struct kobj *kobj_interrupt(void) {
    return &interrupt_obj;
}

/* Bindung der Unterbrechung (Strg+C): Sendeende + die Widerrufer von Quelle und Sendeende */
static struct cap_ref intr;
#define intr_tx intr.obj
static uint64_t     intr_tag;
static int          intr_owner;     // ID des Tasks, der gebunden hat

static struct event_stats st;

/* Etappe 20: alle Geräte-Quellen, in fester Reihenfolge (so stehen sie auch in der Sicherung) */
extern struct ev_source nic_source, mouse_source, screen_source, canvas_source, kbd_source;
static struct ev_source *const sources[] = { &nic_source, &mouse_source, &screen_source, &canvas_source, &kbd_source };
#define NSOURCES (sizeof sources / sizeof sources[0])

static struct ev_source *source_of(enum kobj_type type) {
    for (size_t i = 0; i < NSOURCES; i++) {
        if (sources[i]->type == type) {
            return sources[i];
        }
    }
    return NULL;
}

bool event_source_bound(struct ev_source *s) {
    if (s->bind.obj == NULL) {
        return false;
    }
    if (!chan_kernel_alive(s->bind.obj)) {
        cap_ref_release(&s->bind);      // der Zuhörer ist weg
        return false;
    }
    return true;
}

static bool source_due(struct ev_source *s) {
    // Nur EINE Nachricht unterwegs: wartet schon eine (oder ist sie zurückgehalten), reicht das. Hält der
    // Kanal schon 32 Kernel-Nachrichten zurück, ginge sie verloren — dann warten, bis er abholt (sonst
    // schliefe der Scheduler nie, Review-Fund aus Etappe 19)
    return s->ready() && event_source_bound(s) && !chan_kernel_has(s->bind.obj, s->tag) &&
           !chan_kernel_full(s->bind.obj);
}

bool event_due(void) {
    for (size_t i = 0; i < NSOURCES; i++) {
        if (source_due(sources[i])) {
            return true;
        }
    }
    return false;
}

void event_tick(void) {
    for (size_t i = 0; i < NSOURCES; i++) {
        struct ev_source *s = sources[i];
        if (!source_due(s)) {
            continue;
        }
        s->events++;
        if (s->events <= 4) {           // nicht jedes Mal: der Trace soll nicht volllaufen
            TRACE(TC_DEV, "Gerät (Typ %lu): etwas abzuholen — Nachricht (Marke %lu) an den gebundenen Kanal",
                  (uint64_t)s->type, s->tag);
        }
        kobj_get(s->bind.obj);
        event_post(s->bind.obj, s->tag);
        if (s->posted != NULL) {
            s->posted();
        }
    }
}

void event_post(struct kobj *tx, uint64_t tag) {
    st.posted++;
    task_changed();
    int r = chan_kernel_send(tx, tag);      // passt sie nicht, hält der KANAL sie zurück (bis 32)
    st.delivered += r == 0;
    st.dropped += r != 0;
    kobj_put(tx);
}

bool event_interrupt(void) {
    if (intr_tx == NULL) {
        return false;
    }
    if (!chan_kernel_alive(intr_tx)) {
        // Der Zuhörer ist weg (z. B. die Shell hat geendet): Bindung lösen, Strg+C ist wieder ein Zeichen
        cap_ref_release(&intr);
        st.listening = false;
        return false;
    }
    if (!task_waits_on(intr_owner, intr_tx)) {
        // Als Nachricht nur, wenn der Zuhörer gerade auf genau diesen Kanal wartet (die Shell, während
        // ein Job im Vordergrund läuft). Sonst — er tippt gerade, oder er läuft — ist Strg+C ein
        // Zeichen (3), das er selbst liest: an der Eingabezeile verwirft es die Zeile.
        return false;
    }
    st.interrupts++;
    if (st.interrupts <= 8) {           // nicht jedes Mal: Strg+C gedrückt halten soll den Trace nicht füllen
        TRACE(TC_VM, "Strg+C: als Nachricht (Marke %lu) an den Kanal der Bindung", intr_tag);
    }
    if (chan_kernel_has(intr_tx, intr_tag)) {
        return true;        // ein Strg+C wartet schon: mehr braucht es nicht (und verdrängt so keine Job-Enden)
    }
    kobj_get(intr_tx);
    event_post(intr_tx, intr_tag);
    return true;
}

bool event_external(const struct kobj *rx) {
    if (intr_tx != NULL && chan_same(intr_tx, rx)) {
        return true;
    }
    for (size_t i = 0; i < NSOURCES; i++) {     // Etappe 19/20: auch Netzkarte, Zeiger, Bildschirm
        if (sources[i]->bind.obj != NULL && chan_same(sources[i]->bind.obj, rx)) {
            return true;
        }
    }
    return false;
}

void event_post_ref(struct cap_ref *r, uint64_t tag) {
    struct cap_ref c = *r;
    *r = (struct cap_ref){ 0 };
    event_post(c.obj, tag);                 // übernimmt den Verweis auf das Sendeende
    c.obj = NULL;
    cap_ref_release(&c);                    // ... die Widerrufer gibt es hier ab
}

uint32_t event_revoke_sweep(const struct cap_cut *w, struct cap_drops *d) {
    uint32_t n = 0;
    for (size_t i = 0; i < NSOURCES; i++) {
        n += cap_ref_cut(&sources[i]->bind, w, d) ? 1 : 0;      // Etappe 19/20: die Geräte-Bindungen
    }
    if (cap_ref_cut(&intr, w, d)) {
        st.listening = false;               // Strg+C ist wieder ein Zeichen
        n++;
    }
    return n;
}

const char *event_bind(struct vm_task *t, cap_handle h, cap_handle tx, uint64_t tag) {
    struct cap_entry *src, *dst;
    const char *err = cap_lookup(&t->caps, h, CAP_R_READ, &src);
    if (err != NULL) {
        return err;
    }
    err = cap_lookup(&t->caps, tx, CAP_R_WRITE, &dst);
    if (err != NULL) {
        return err;
    }
    if (!chan_is_tx(dst->obj)) {
        return "notify: das zweite Handle ist kein Sendeende eines Kanals";
    }
    // Die Bindung hängt an den Widerrufern BEIDER Handles: wird eins davon widerrufen, ist sie weg
    // (sonst bliebe eine Bindung als Weg am Widerruf vorbei)
    struct kobj *via[CAP_VIA];
    uint8_t nvia = 0;
    for (int k = 0; k < 2; k++) {
        const struct cap_entry *e = k == 0 ? dst : src;
        for (uint8_t i = 0; i < e->nvia; i++) {
            if (cap_via_has((const struct kobj *const *)via, nvia, e->via[i])) {
                continue;
            }
            if (nvia == CAP_VIA) {
                return "notify: die beiden Handles hängen zusammen an mehr als 4 Widerrufern";
            }
            via[nvia++] = e->via[i];
        }
    }
    if (src->obj->type != KOBJ_TASK && src->obj->type != KOBJ_INTERRUPT && source_of(src->obj->type) == NULL) {
        return "notify: dieses Objekt meldet keine Ereignisse (nur Task, Unterbrechung, Netzkarte, Zeiger, Bildschirm)";
    }
    if (src->obj->type == KOBJ_TASK && (src->rights & CAP_R_WRITE) == 0) {
        // Wie kill: wer das Ende eines Tasks bestellt, ersetzt eine frühere Bestellung — das darf
        // nur, wer den Task auch steuern darf (Schreibrecht), nicht jeder, der ihn nur ansehen darf
        return "notify: auf einen Task nur mit Schreibrecht (wie kill)";
    }
    struct cap_ref ref = { .obj = dst->obj, .rights = dst->rights, .nvia = nvia };
    kobj_get(dst->obj);
    for (uint8_t i = 0; i < nvia; i++) {
        ref.via[i] = via[i];
        kobj_get(via[i]);
    }
    switch (src->obj->type) {
    case KOBJ_TASK:
        task_watch(src->obj, &ref, tag);            // übernimmt die Verweise
        return NULL;
    case KOBJ_INTERRUPT: {
        struct cap_ref old = intr;
        intr = ref;
        cap_ref_release(&old);
        intr_tag = tag;
        intr_owner = t->owner ? ((struct task *)t->owner)->id : 0;
        st.listening = true;
        TRACE(TC_VM, "Strg+C geht ab jetzt als Nachricht an Task %lu (Marke %lu)",
              (uint64_t)(t->owner ? ((struct task *)t->owner)->id : 0), tag);
        return NULL;
    }
    default: {                                      // Etappe 19/20: ein Gerät (übernimmt die Verweise)
        struct ev_source *s = source_of(src->obj->type);
        int id = t->owner ? ((struct task *)t->owner)->id : 0;
        if (src->obj->type == KOBJ_CANVAS && (id == 0 || gfx_owner() != id)) {
            // "Eine Leinwand hat sich geändert" gibt es nur einmal — binden darf es nur, wer den Bildschirm
            // hat (sonst nähme jedes Programm dem Desktop die Meldung weg, Review-Fund)
            cap_ref_release(&ref);
            return "notify: auf Leinwände nur, wer den Bildschirm übernommen hat";
        }
        struct cap_ref old = s->bind;
        s->bind = ref;
        cap_ref_release(&old);
        s->tag = tag;
        s->owner = t->owner ? ((struct task *)t->owner)->id : 0;
        TRACE(TC_DEV, "Gerät (Typ %lu) meldet sich ab jetzt bei Task %lu (Marke %lu)", (uint64_t)src->obj->type,
              (uint64_t)s->owner, tag);
        return NULL;
    }
    }
}

const struct event_stats *event_stats(void) {
    return &st;
}

/* ===== Etappe 15: die Strg+C-Bindung sichern und laden ====================== */

void event_ckpt_collect(struct ckpt_w *w) {
    ckpt_collect_ref(w, &intr);
    for (size_t i = 0; i < NSOURCES; i++) {
        ckpt_collect_ref(w, &sources[i]->bind);
    }
}

void event_ckpt_save(struct ckpt_w *w) {
    ckpt_wref(w, &intr);
    ckpt_w64(w, intr_tag);
    ckpt_w32(w, (uint32_t)intr_owner);
    for (size_t i = 0; i < NSOURCES; i++) {     // Etappe 19/20: die Geräte-Bindungen
        ckpt_wref(w, &sources[i]->bind);
        ckpt_w64(w, sources[i]->tag);
        ckpt_w32(w, (uint32_t)sources[i]->owner);
    }
}

static struct cap_ref pending_ref;
static uint64_t       pending_tag;
static int            pending_owner;

void event_ckpt_load(struct ckpt_r *r) {
    ckpt_rref(r, &pending_ref);
    pending_tag = ckpt_r64(r);
    pending_owner = (int)ckpt_r32(r);
    if (pending_ref.obj != NULL && !chan_is_tx(pending_ref.obj)) {
        ckpt_fail(r, "Strg+C-Bindung zeigt nicht auf ein Sendeende");
    }
    for (size_t i = 0; i < NSOURCES; i++) {
        struct ev_source *s = sources[i];
        ckpt_rref(r, &s->pending_ref);
        s->pending_tag = ckpt_r64(r);
        s->pending_owner = (int)ckpt_r32(r);
        if (s->pending_ref.obj != NULL && !chan_is_tx(s->pending_ref.obj)) {
            ckpt_fail(r, "Bindung eines Geräts zeigt nicht auf ein Sendeende");
        }
    }
}

/* Erst wenn die ganze Welt geladen ist, gilt die Bindung (sonst Verweise wieder abgeben) */
void event_ckpt_end(bool ok) {
    // Erst wenn die ganze Welt geladen ist, gelten die Geräte-Bindungen (sonst Verweise wieder abgeben).
    // Was beim Sichern unterwegs war (Rahmen, Mausbewegungen), ist verloren — die Außenwelt.
    for (size_t i = 0; i < NSOURCES; i++) {
        struct ev_source *s = sources[i];
        if (!ok) {
            cap_ref_release(&s->pending_ref);
            continue;
        }
        cap_ref_release(&s->bind);
        s->bind = s->pending_ref;
        s->pending_ref = (struct cap_ref){ 0 };
        s->tag = s->pending_tag;
        s->owner = s->pending_owner;
    }
    if (!ok) {
        cap_ref_release(&pending_ref);
        return;
    }
    cap_ref_release(&intr);
    intr = pending_ref;
    pending_ref = (struct cap_ref){ 0 };
    intr_tag = pending_tag;
    intr_owner = pending_owner;
    st.listening = intr.obj != NULL;
}
