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

/* Vorgemerkte Nachrichten, die noch nicht in ihren Kanal passten */
#define PENDING 64
static struct { struct kobj *tx; uint64_t tag; } pending[PENDING];
static int npending;
static struct event_stats st;

void event_post(struct kobj *tx, uint64_t tag) {
    st.posted++;
    // Zuerst direkt versuchen: meist ist Platz
    if (npending == 0) {
        int r = chan_kernel_send(tx, tag);
        if (r != 1) {
            st.delivered += r == 0;
            st.dropped += r != 0;
            kobj_put(tx);
            return;
        }
    }
    if (npending == PENDING) {
        st.dropped++;               // kann nur ein Programm erreichen, das nie abholt
        kobj_put(tx);
        return;
    }
    pending[npending].tx = tx;
    pending[npending].tag = tag;
    npending++;
}

void event_deliver(void) {
    int keep = 0;
    for (int i = 0; i < npending; i++) {
        int r = chan_kernel_send(pending[i].tx, pending[i].tag);
        if (r == 1) {
            pending[keep++] = pending[i];       // immer noch voll: Reihenfolge bleibt erhalten
            continue;
        }
        st.delivered += r == 0;
        st.dropped += r != 0;                   // Empfangsende gibt es nicht mehr
        kobj_put(pending[i].tx);
    }
    npending = keep;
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
    st.interrupts++;
    TRACE(TC_VM, "Strg+C: als Nachricht (Marke %lu) an den Kanal der Bindung", intr_tag);
    // Mehrmals Strg+C, bevor jemand abholt: eine Nachricht reicht
    for (int i = 0; i < npending; i++) {
        if (pending[i].tx == intr_tx && pending[i].tag == intr_tag) {
            return true;
        }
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
