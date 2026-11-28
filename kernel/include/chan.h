#pragma once
#include "cap.h"
#include "vm.h"

/* Nachrichtenkanäle (Etappe 8). */

const char *chan_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out);
const char *chan_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out);
bool        chan_wakeable(struct vm_task *t);
