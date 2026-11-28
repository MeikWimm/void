#include "chan.h"

/* Platzhalter bis Etappe 8 */

const char *chan_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out) {
    (void)t; (void)e; (void)op; (void)a; (void)n; (void)out;
    return "unbekannter Objekttyp";
}

const char *chan_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out) {
    (void)t; (void)e; (void)op; (void)a; (void)n; (void)out;
    return "diese Operation liefert kein Handle";
}

bool chan_wakeable(struct vm_task *t) {
    (void)t;
    return false;
}
