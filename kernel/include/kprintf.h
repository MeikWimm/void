#pragma once
#include <stdarg.h>
#include <stddef.h>

/*
 * printf für den Kernel. Ausgabe geht gleichzeitig auf die serielle
 * Schnittstelle und die Bildschirmkonsole.
 *
 * Unterstützt:  %d %i %u %x %X %o %c %s %p %%
 * Flags:        - (links) 0 (Nullen) + (Vorzeichen) # (0x-Präfix)
 * Breite:       Zahl oder *        Präzision: .Zahl oder .*  (bei %s: max. Länge)
 * Länge:        hh h l ll z
 *
 * Das format-Attribut lässt GCC die Argumente prüfen wie beim echten printf.
 */

__attribute__((format(printf, 1, 2)))
int kprintf(const char *fmt, ...);
int kvprintf(const char *fmt, va_list ap);

/* Genau n Bytes ausgeben (dürfen '\0' enthalten), z. B. Text aus einem VM-Programm. */
void kwrite(const char *s, size_t n);

__attribute__((format(printf, 3, 4)))
int ksnprintf(char *buf, size_t size, const char *fmt, ...);
int kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
