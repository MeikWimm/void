#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * panic("...", ...) — unrettbarer Fehler im Kernel.
 * Gibt Meldung, Datei:Zeile und einen Stack-Trace aus und hält die CPU an.
 * Die Adressen im Stack-Trace lassen sich auflösen mit:
 *     addr2line -f -e build/void.elf <adresse>
 */

#define panic(...) panic_at(__FILE__, __LINE__, __VA_ARGS__)

/* Wie assert(), aber im Kernel immer aktiv. */
#define kassert(cond) \
    do { if (!(cond)) panic("Assertion fehlgeschlagen: %s", #cond); } while (0)

__attribute__((noreturn, format(printf, 3, 4)))
void panic_at(const char *file, int line, const char *fmt, ...);

/*
 * Für alle, die selbst eine Fehlerausgabe machen (z. B. exceptions.c):
 *   if (!panic_enter("Page Fault", rip)) halt_forever();
 *   ... ausgeben ...
 *   panic_halt();
 * panic_enter() schaltet Interrupts ab und liefert false, wenn wir schon in
 * einer Panic stecken — dann nichts mehr ausgeben, nur anhalten. `what` und
 * `where` beschreiben den Fehler für genau diesen Fall (verschachtelte Panic).
 */
bool panic_enter(const char *what, uint64_t where);
__attribute__((noreturn)) void panic_halt(void);

/* Stack-Trace entlang der rbp-Kette (für panic). */
void stack_trace_from(uint64_t rbp);

/*
 * Stack-Trace für eine Exception: zuerst der fehlerhafte Befehl `rip`, dann
 * — mit "?" markiert — ein vermuteter Aufrufer von [rsp] (falls die Funktion
 * noch keinen Frame hatte), dann die rbp-Kette.
 */
void stack_trace_fault(uint64_t rip, uint64_t rbp, uint64_t rsp);

/* Einen Stack [lo, hi) bekannt machen, damit der Stack-Walker darin lesen darf. */
void stack_register(void *lo, void *hi);
