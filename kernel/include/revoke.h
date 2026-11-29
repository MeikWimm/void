#pragma once
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Widerruf (Etappe 13): der Caretaker von Redell (1974), wie in KeyKOS und E.
 *
 * Wer ein Handle weitergibt, gibt es für immer weg — es sei denn, er gibt es
 * über einen WIDERRUFER weiter:
 *
 *   w  = revoker()          neuer Widerrufer (Handle mit Lesen, Schreiben, Weitergeben)
 *   h2 = wrap(h, w)         Kopie von h, die an w hängt; h selbst bleibt, wie es war
 *   revoke(w)               alle Kopien, die an w hängen, sind weg — ÜBERALL
 *
 * "Überall" heißt: in jeder Handle-Tabelle, in Nachrichten, die noch unterwegs
 * sind, und in notify-Bindungen. Auch Kopien von Kopien: restrict, spawn und
 * send geben die Widerrufer mit, ein Handle kann sich nicht von ihnen lösen.
 * Wer h2 weitergereicht hat, kann nicht verhindern, dass es zurückgenommen wird
 * — und genau das macht es sicher, es überhaupt weiterzugeben.
 *
 * Danach ist es, als hätte jeder Halter das Handle geschlossen: das Objekt
 * verliert diese Verweise sofort (ein Kanal ohne Sendeende liefert beim
 * Empfänger -1). Nur der alte Handle-Wert bleibt als "Grabstein" stehen: wer
 * ihn benutzt, wird mit "Handle wurde widerrufen" abgebrochen; is_none ist
 * für ihn wahr, und drop räumt ihn weg.
 *
 * Widerrufer sind selbst Handles: man kann sie einschränken (nur lesen = nur
 * wrap, nicht revoke), weitergeben und ihrerseits an Widerrufer hängen.
 */

cap_handle  revoke_new(struct vm_task *t, const char **err);                                // cap.revoker
const char *revoke_wrap(struct vm_task *t, cap_handle h, cap_handle w, cap_handle *out);     // cap.wrap
/* cap.call auf einen Widerrufer: 0 revoke() -> 1 umgelegt / 0 war es schon, 1 revoked() -> 0/1 */
const char *revoke_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out);

/* Widerrufer neu (Kernel-intern, für die Schritt-Seite) und umlegen. extra: eine Handle-Tabelle,
   die nicht zu einem Task gehört (Startprogramme, Schritt-Seite) — wird mit durchsucht. */
struct kobj *revoker_create(void);
uint32_t     revoke_now(struct kobj *w, struct cap_table *extra);   // -> abgeschnittene Handles
/* Etappe 17: allgemein abschneiden, was c trifft (revoke_now ist der Fall "hängt an w") */
uint32_t     revoke_cut(const struct cap_cut *c, struct cap_table *extra);
uint32_t     revoker_id(const struct kobj *w);

struct revoke_stats {
    uint64_t created, revoked, cut, passes;
};
const struct revoke_stats *revoke_stats(void);
struct bank_charge;
struct bank_charge *revoker_charge(struct kobj *o);   // Etappe 17

/* Etappe 15: sichern und laden (ckpt.c) */
bool         revoker_is_revoked(const struct kobj *w);
struct kobj *revoker_ckpt_make(uint32_t id, bool revoked);
uint32_t     revoker_next_id(void);
void         revoker_set_next_id(uint32_t id);
