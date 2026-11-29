#include "event.h"
#include "chan.h"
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

/* Bindung der Unterbrechung (Strg+C) */
static struct kobj *intr_tx;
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
        kobj_put(intr_tx);
        intr_tx = NULL;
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
    return intr_tx != NULL && chan_same(intr_tx, rx);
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
    switch (src->obj->type) {
    case KOBJ_TASK:
        // Wie kill: wer das Ende eines Tasks bestellt, ersetzt eine frühere Bestellung — das darf
        // nur, wer den Task auch steuern darf (Schreibrecht), nicht jeder, der ihn nur ansehen darf
        if ((src->rights & CAP_R_WRITE) == 0) {
            return "notify: auf einen Task nur mit Schreibrecht (wie kill)";
        }
        kobj_get(dst->obj);
        task_watch(src->obj, dst->obj, tag);        // übernimmt den Verweis
        return NULL;
    case KOBJ_INTERRUPT:
        kobj_get(dst->obj);
        if (intr_tx != NULL) {
            kobj_put(intr_tx);
        }
        intr_tx = dst->obj;
        intr_tag = tag;
        intr_owner = t->owner ? ((struct task *)t->owner)->id : 0;
        st.listening = true;
        TRACE(TC_VM, "Strg+C geht ab jetzt als Nachricht an Task %lu (Marke %lu)",
              (uint64_t)(t->owner ? ((struct task *)t->owner)->id : 0), tag);
        return NULL;
    default:
        return "notify: dieses Objekt meldet keine Ereignisse (nur Task und Unterbrechung)";
    }
}

const struct event_stats *event_stats(void) {
    return &st;
}
