#pragma once
#include "cap.h"
#include "vm.h"

/* Nachrichtenkanäle (Etappe 8). */

const char *chan_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out);
const char *chan_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out);
bool        chan_wakeable(struct vm_task *t);

/* Für Kernel-Nachrichten (event.c). tx ist ein Sendeende. */
int         chan_kernel_send(struct kobj *tx, uint64_t tag);   // 0 zugestellt, 1 Schlange voll, -1 kein Empfänger
bool        chan_kernel_alive(const struct kobj *tx);           // gibt es das Empfangsende noch?
bool        chan_kernel_has(const struct kobj *tx, uint64_t tag);   // wartet schon eine Kernel-Nachricht mit tag?
bool        chan_kernel_full(const struct kobj *tx);    // Etappe 19: passt keine Kernel-Nachricht mehr hinein?
bool        chan_is_tx(const struct kobj *o);
bool        chan_same(const struct kobj *a, const struct kobj *b);  // zwei Enden desselben Kanals?
/* Etappe 19, chan.owns: ist h ein Sendeende des Kanals von rx (Leserecht auf rx)? *out 1/0 */
const char *chan_owns(struct vm_task *t, cap_handle h, cap_handle rx, uint64_t *out);

/* Für die Verklemmungs-Analyse (task.c) */
struct kobj *chan_tx_of(const struct kobj *end);                 // Sendeende-Objekt des Kanals
struct kobj *chan_rx_of(const struct kobj *end);                 // Empfangsende-Objekt des Kanals
bool         chan_carries(const struct kobj *rx, const struct kobj *o, uint32_t need);  // trägt eine wartende Nachricht o (mit diesen Rechten)?
/* Etappe 13: in allen wartenden Nachrichten abschneiden, was an Widerrufer w hängt */
struct bank_charge;
struct bank_charge *chan_charge(struct kobj *o);    // Etappe 17 (nur am Empfangsende)
uint32_t    chan_revoke_sweep(const struct cap_cut *w, struct cap_drops *d);
/* Etappe 15: sichern und laden (ckpt.h) */
struct ckpt_w;
struct ckpt_r;
void         chan_ckpt_collect(struct ckpt_w *w);
uint32_t     chan_ckpt_count(void);
bool         chan_ckpt_ident(const struct kobj *o, uint32_t *idx, bool *rx);
void         chan_ckpt_save(struct ckpt_w *w);
void         chan_ckpt_begin(struct ckpt_r *r, uint32_t n);
struct kobj *chan_ckpt_obj(struct ckpt_r *r, uint32_t idx, bool rx);
void         chan_ckpt_load(struct ckpt_r *r);
void         chan_ckpt_disarm(void);            // Laden gescheitert: die Aufräum-Schritte, in dieser Reihenfolge
void         chan_ckpt_release_messages(void);
void         chan_ckpt_end(bool ok);            // ok: die Kanäle gehören jetzt der Welt; sonst wieder weg
cap_handle  chan_new(struct vm_task *t, const char **err);         // Empfangsende eines neuen Kanals
/* nowait (Etappe 18, chan.trysend): bei voller Schlange nicht warten, sondern -2 */
const char *chan_send(struct vm_task *t, cap_handle h, uint64_t adr, uint64_t len, const cap_handle *hs,
                      uint8_t n, bool nowait, uint64_t *result);    // result: 0 gesendet, -1 niemand empfängt, -2 voll
void        chan_badge_stats(uint64_t *minted, uint64_t *badged);   // Etappe 18: für die Erklär-Seite
