#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Handle-Listen (Etappe 16): ein Kernel-Objekt, das Handles aufbewahrt — wie ein
 * Schlüsselbund, oder ein "Node" in KeyKOS/EROS und eine CNode in seL4.
 *
 * Warum? Handles dürfen nicht im Programmspeicher stehen (dort wären sie nur Zahlen und
 * damit fälschbar), und die eigene Handle-Tabelle hat nur 32 Plätze. Eine Liste hält bis
 * zu 256 Handles AUSSERHALB der Tabelle — mit ihren Rechten und Widerrufern:
 *
 *   l = hlist(n)           neue Liste mit n leeren Plätzen (Handle: lesen, schreiben, weitergeben)
 *   hput(l, i, h)          Kopie von h in Platz i (braucht Schreibrecht auf l und Weitergaberecht
 *                          auf h — es verlässt ja die eigene Tabelle); none() leert den Platz
 *   h = hget(l, i)         Kopie aus Platz i in die eigene Tabelle (Leserecht auf l); leer: none()
 *   hlen(l)                Anzahl Plätze (braucht kein Recht)
 *
 * Eine Liste ist selbst ein Handle: mit restrict(l, R_READ) gibt man jemandem einen Bund, aus
 * dem er nur nehmen kann; mit nur R_WRITE einen Briefkasten, in den er nur legen kann.
 *
 * Keine Kreise: Listen dürfen keine Listen enthalten und keine Empfangsenden (wie bei
 * Nachrichten) — sonst könnte eine Liste sich selbst am Leben halten und nie freigegeben werden.
 */

#define HLIST_MAX 256
/* Bis Etappe 17 Kontingente bringt: höchstens so viele Plätze in allen Listen zusammen (~450 KiB) */
#define HLIST_TOTAL 8192

/* list.new: n außerhalb 1..256 ist ein Programmierfehler (*err, Abbruch); kein Speicher, Tabelle voll
   oder zu viele Plätze insgesamt: das leere Handle, der Grund steht für err.text bereit */
cap_handle  hlist_new(struct vm_task *t, uint64_t n, const char **err);
const char *hlist_put(struct vm_task *t, cap_handle l, uint64_t i, cap_handle h);          // list.put
/* cap.call auf eine Liste: 0 len() */
const char *hlist_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       uint64_t *out);
/* cap.callh auf eine Liste: 0 get(i) */
const char *hlist_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out);

/* Dasselbe auf einer beliebigen Handle-Tabelle (Schritt-Seite im Erklär-Werkzeug) */
struct kobj *hlist_create(uint32_t n);
const char  *hlist_put_tab(struct cap_table *t, cap_handle l, uint64_t i, cap_handle h);
const char  *hlist_get_tab(struct cap_table *t, cap_handle l, uint64_t i, cap_handle *out);

/* Widerruf (revoke.c): alle Plätze aller Listen absuchen */
uint32_t     hlist_revoke_sweep(const struct cap_cut *w, struct cap_drops *d);

/* Verklemmungs-Suche (task.c): hält die Liste ein Handle auf o mit diesen Rechten? Und: gibt es
   irgendwo in einer Liste ein Handle auf o, für das ok(ref, ctx) gilt? */
bool         hlist_carries(const struct kobj *list, const struct kobj *o, uint32_t need);
bool         hlist_any_ref(const struct kobj *o, bool (*ok)(const struct cap_ref *r, const void *ctx),
                           const void *ctx);

struct hlist_stats {
    uint64_t created, freed, puts, gets, cut;
    uint32_t alive, slots;      // jetzt lebende Listen, Plätze darin zusammen
};
const struct hlist_stats *hlist_stats(void);
struct bank_charge;
struct bank_charge *hlist_charge(struct kobj *o);     // Etappe 17

/* Etappe 15: sichern und laden (ckpt.c) — wie bei den Kanälen */
struct ckpt_w;
struct ckpt_r;
void         hlist_ckpt_collect(struct ckpt_w *w);
uint32_t     hlist_ckpt_count(void);
void         hlist_ckpt_ident(const struct kobj *o, uint32_t *idx, uint32_t *n);
void         hlist_ckpt_save(struct ckpt_w *w);
void         hlist_ckpt_begin(struct ckpt_r *r, uint32_t count);
struct kobj *hlist_ckpt_obj(struct ckpt_r *r, uint32_t idx, uint32_t n);
void         hlist_ckpt_load(struct ckpt_r *r);
void         hlist_ckpt_disarm(void);           // gescheitert: Listen geben sich nicht mehr selbst frei
void         hlist_ckpt_release(void);          // ... und lassen ihre Verweise los
void         hlist_ckpt_end(bool ok);
