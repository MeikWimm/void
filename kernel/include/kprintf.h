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
void kwrite_serial(const char *s, size_t n);    // Etappe 20b: nur seriell (Spiegel des Haupt-Terminals)

__attribute__((format(printf, 3, 4)))
int ksnprintf(char *buf, size_t size, const char *fmt, ...);
int kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

/*
 * Ausgabe-Ring (kprintf.c): kprintf formatiert in einen Ring und leert ihn dann mit
 * eingeschalteten Interrupts auf Serial + Bildschirm. In Interrupt-Handlern wird nur
 * eingereiht; kprintf_flush() leert, was liegen geblieben ist (z. B. vor hlt).
 */
#include <stdint.h>
void kprintf_flush(void);
void kprintf_panic_mode(void);          // ab jetzt direkt ausgeben (panic_enter)

struct kprintf_stats {
    uint64_t bytes;         // durch den Ring gegangen
    uint64_t drains;        // so oft geleert
    uint64_t dropped;       // verworfen (Ring voll)
    uint32_t max_used;      // höchster Füllstand
    uint32_t ring_size;
};
const struct kprintf_stats *kprintf_stats(void);
