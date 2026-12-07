#pragma once
#include <stddef.h>
#include <stdint.h>
#include "kprintf.h"

/*
 * Ereignis-Rekorder: zeichnet auf, was der Kernel tut — ab dem ersten Befehl.
 *
 * Ein Ereignis ist nur: Zeitstempel (CPU-Takte), Phase, Kategorie, ein Zeiger
 * auf einen festen Format-Text und bis zu 4 Zahlen. Formatiert wird erst beim
 * Anzeigen. Dadurch ist TRACE() billig und sicher überall aufrufbar: vor dem
 * Heap, in Exceptions, später in Interrupts.
 *
 *   TRACE(TC_MEM, "PMM: %lu Seiten frei", free_pages);
 *
 * Höchstens 4 Argumente (mehr ist ein Compile-Fehler). Alle müssen in
 * uint64_t passen: Zahlen als %lu/%lx, Adressen als (uint64_t)ptr mit %#lx.
 * Kein %s und kein %p: Strings müssten bis zur Anzeige gültig bleiben, und
 * %p passt nicht zu uint64_t.
 */

enum trace_cat {
    TC_BOOT,    // Boot-Ablauf
    TC_CPU,     // GDT, IDT, Register
    TC_MEM,     // PMM, Seitentabellen, Heap
    TC_INT,     // Interrupts (ab Etappe 4)
    TC_ERR,     // Exceptions, Panic
    TC_TEST,    // Selbsttests
    TC_VM,      // Bytecode-VM: Verifier, Programme
    TC_DEV,     // Etappe 14: Geräte (PCI, virtio)
    TC_COUNT
};

/* Die Phasen des Starts — im Schritt-Modus je eine Seite (explain.c). */
enum phase {
    PH_FIRMWARE,    // vor void: Firmware und Limine
    PH_ENTRY,       // _start: eigener Stack
    PH_GDT,
    PH_IDT,
    PH_BOOTINFO,    // Limine-Antworten kopiert
    PH_CONSOLE,
    PH_PMM,
    PH_VMM,
    PH_RECLAIM,
    PH_HEAP,
    PH_OUTPUT,      // Etappe 10: Ausgabe über Ring und Schattenbild
    PH_SELFTEST,
    PH_ACPI,        // Etappe 4: Hardware-Beschreibung lesen
    PH_APIC,        // Interrupt-Controller
    PH_TIMER,       // Zeit messen, Timer-Interrupt
    PH_KEYBOARD,    // Tastatur per Interrupt
    PH_PCI,         // Etappe 14: PCI absuchen, virtio-blk in Betrieb nehmen
    PH_VM,          // Etappe 5: Programme prüfen und ausführen
    PH_CAPS,        // Etappe 6: Capabilities
    PH_TASKS,       // Etappe 7: Tasks ohne fork, Scheduler
    PH_CHANNELS,    // Etappe 8: Nachrichten zwischen Tasks
    PH_REVOKE,      // Etappe 13: Handles verleihen und zurücknehmen
    PH_HLIST,       // Etappe 16: Handle-Listen
    PH_BANK,        // Etappe 17: Speicherbänke
    PH_ABLAGE,      // Etappe 18: Marken und die Ablage
    PH_BAUEN,       // Etappe 21: Programme aus Bytes (Katalog.build)
    PH_DISK,        // Etappe 14: die Platte als Capability
    PH_NET,         // Etappe 19: die Netzkarte als Capability
    PH_PERSIST,     // Etappe 15: Sicherung der Welt suchen
    PH_SHELL,       // Etappe 9: die Shell
    PH_DONE,
    PH_COUNT
};

struct trace_event {
    uint64_t    tsc;        // CPU-Takte seit dem ersten Ereignis
    const char *fmt;
    uint64_t    a[4];
    uint16_t    phase;
    uint8_t     cat;
    uint8_t     nargs;
    uint32_t    seq;
};

/* Zustand der CPU, wie Limine sie übergeben hat (in trace_init gesichert). */
struct entry_state {
    uint64_t rsp;           // Limines Stack (von entry.S gesichert, vor dem Wechsel)
    uint64_t cr0, cr3, cr4, efer, rflags;
};

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void trace_init(void);                  // allererster Aufruf in kmain
void trace_phase(enum phase p);         // neue Phase beginnt
void trace_record(uint8_t cat, const char *fmt, int nargs, const uint64_t *args);

size_t                     trace_count(void);
size_t                     trace_dropped(void);
const struct trace_event  *trace_get(size_t i);
uint64_t                   trace_phase_start(enum phase p);   // Takte; ~0 = Phase nie erreicht
uint64_t                   trace_phase_paused(enum phase p);  // Takte, in denen die Phase auf eine Taste wartete
void                       trace_add_pause(uint64_t cycles);  // ... der aktuellen Phase zurechnen
enum phase                 trace_current_phase(void);
const struct entry_state  *trace_entry_state(void);
const char                *trace_cat_name(uint8_t cat);
void                       trace_print_event(const struct trace_event *e);

/* Zeit: sobald timer.c die TSC-Frequenz gemessen hat, können Takte in µs umgerechnet werden. */
void     trace_set_tsc_hz(uint64_t hz);
uint64_t trace_tsc_hz(void);                // 0 = noch nicht gemessen
uint64_t trace_now(void);                   // Takte seit trace_init
uint64_t trace_tsc_to_us(uint64_t cycles);

/* Argumente zählen: Größe des Arrays {0, args...} minus 1 — funktioniert für jede Anzahl. */
#define TRACE_NARGS(...) ((int)(sizeof((const uint64_t[]){ 0, ##__VA_ARGS__ }) / sizeof(uint64_t)) - 1)

/*
 * Das "if (0) kprintf(...)" wird nie ausgeführt — es lässt nur GCC das
 * Format gegen die Argumente prüfen, genau wie bei einem echten printf.
 */
#define TRACE(cat, fmt, ...)                                                        \
    do {                                                                            \
        if (0) kprintf(fmt, ##__VA_ARGS__);                                         \
        _Static_assert(TRACE_NARGS(__VA_ARGS__) <= 4, "TRACE: hoechstens 4 Argumente"); \
        trace_record((cat), (fmt), TRACE_NARGS(__VA_ARGS__),                        \
                     &((const uint64_t[]){ 0, ##__VA_ARGS__ })[1]);                 \
    } while (0)
