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
bool        chan_is_tx(const struct kobj *o);
bool        chan_same(const struct kobj *a, const struct kobj *b);  // zwei Enden desselben Kanals?
cap_handle  chan_new(struct vm_task *t, const char **err);         // Empfangsende eines neuen Kanals
const char *chan_send(struct vm_task *t, cap_handle h, uint64_t adr, uint64_t len, const cap_handle *hs,
                      uint8_t n, uint64_t *result);    // result: 0 gesendet, -1 niemand empfängt
