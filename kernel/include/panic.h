#pragma once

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
