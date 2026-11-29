#pragma once
#include "cap.h"
#include "vm.h"

/* Nachrichtenkanäle (Etappe 8). */

const char *chan_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out);
const char *chan_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out);
bool        chan_wakeable(struct vm_task *t);
cap_handle  chan_new(struct vm_task *t, const char **err);         // Empfangsende eines neuen Kanals
const char *chan_send(struct vm_task *t, cap_handle h, uint64_t adr, uint64_t len, const cap_handle *hs,
                      uint8_t n, uint64_t *result);    // result: 0 gesendet, -1 niemand empfängt
