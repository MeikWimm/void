#pragma once
#include "idt.h"

void exceptions_init(void);   // eigene Handler für behebbare Exceptions eintragen (z. B. int3)

/*
 * Unbehandelte CPU-Exception: alles ausgeben, was wir wissen, und anhalten.
 * `cr2` = Fehleradresse bei Page Faults — muss *sofort* beim Eintritt gelesen
 * werden, weil jeder weitere Page Fault (auch während der Ausgabe) CR2 überschreibt.
 */
__attribute__((noreturn))
void exception_fatal(struct interrupt_frame *frame, uint64_t cr2);
