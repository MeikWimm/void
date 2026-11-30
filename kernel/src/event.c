#include "event.h"
#include "ckpt.h"
#include "chan.h"
#include "nic.h"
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
    return (intr_tx != NULL && chan_same(intr_tx, rx)) || nic_external(rx);     // Etappe 19: auch die Netzkarte
}

void event_post_ref(struct cap_ref *r, uint64_t tag) {
    struct cap_ref c = *r;
    *r = (struct cap_ref){ 0 };
    event_post(c.obj, tag);                 // übernimmt den Verweis auf das Sendeende
    c.obj = NULL;
    cap_ref_release(&c);                    // ... die Widerrufer gibt es hier ab
}

uint32_t event_revoke_sweep(const struct cap_cut *w, struct cap_drops *d) {
    uint32_t n = nic_revoke_sweep(w, d);    // Etappe 19: die Bindung der Netzkarte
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
    if (src->obj->type != KOBJ_TASK && src->obj->type != KOBJ_INTERRUPT && src->obj->type != KOBJ_NIC) {
        return "notify: dieses Objekt meldet keine Ereignisse (nur Task, Unterbrechung und Netzkarte)";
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
    case KOBJ_NIC:
        nic_bind(t, &ref, tag);                     // Etappe 19: empfangene Rahmen (übernimmt die Verweise)
        return NULL;
    default: {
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
    }
}

const struct event_stats *event_stats(void) {
    return &st;
}

/* ===== Etappe 15: die Strg+C-Bindung sichern und laden ====================== */

void event_ckpt_collect(struct ckpt_w *w) {
    ckpt_collect_ref(w, &intr);
    nic_ckpt_collect(w);
}

void event_ckpt_save(struct ckpt_w *w) {
    ckpt_wref(w, &intr);
    ckpt_w64(w, intr_tag);
    ckpt_w32(w, (uint32_t)intr_owner);
    nic_ckpt_save(w);                       // Etappe 19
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
    nic_ckpt_load(r);                       // Etappe 19
}

/* Erst wenn die ganze Welt geladen ist, gilt die Bindung (sonst Verweise wieder abgeben) */
void event_ckpt_end(bool ok) {
    nic_ckpt_end(ok);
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
