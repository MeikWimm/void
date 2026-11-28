#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Zugriff auf CPU-Register, die C nicht kennt. */

#define DEFINE_READ_CR(n) \
    static inline uint64_t read_cr##n(void) { \
        uint64_t v; \
        __asm__ volatile ("mov %%cr" #n ", %0" : "=r"(v)); \
        return v; \
    }

DEFINE_READ_CR(0)   // Steuerbits: Protected Mode, Paging, Write-Protect, ...
DEFINE_READ_CR(2)   // Adresse, die den letzten Page Fault ausgelöst hat
DEFINE_READ_CR(3)   // physische Adresse der obersten Seitentabelle
DEFINE_READ_CR(4)   // Erweiterungen: PAE, SSE-Erlaubnis, ...

#define CR4_MCE (1ULL << 6)     // Machine-Check-Exception erlaubt

static inline void write_cr4(uint64_t v) {
    __asm__ volatile ("mov %0, %%cr4" : : "r"(v) : "memory");
}

/* MSRs ("Model-Specific Registers"): Konfigurationsregister mit 32-Bit-Nummer. */
#define MSR_EFER      0xC0000080
#define EFER_NXE      (1ULL << 11)    // No-Execute-Bit in Seitentabellen erlaubt
#define MSR_PAT       0x277           // Page Attribute Table: 8 Cache-Typen à 8 Bit
#define PAT_TYPE_WC   0x01            // Write-Combining

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t v) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)) : "memory");
}

static inline void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

/* Kann die CPU Seiten als "nicht ausführbar" markieren? (CPUID 0x80000001, EDX Bit 20) */
static inline bool cpu_has_nx(void) {
    uint32_t a, b, c, d;
    cpuid(0x80000000, &a, &b, &c, &d);
    if (a < 0x80000001) {
        return false;
    }
    cpuid(0x80000001, &a, &b, &c, &d);
    return d & (1u << 20);
}

static inline uint16_t read_cs(void) {
    uint16_t v;
    __asm__ volatile ("mov %%cs, %0" : "=r"(v));
    return v;
}

static inline uint16_t read_tr(void) {
    uint16_t v;
    __asm__ volatile ("str %0" : "=r"(v));
    return v;
}

/*
 * Kritische Abschnitte: solange nur eine CPU läuft, reicht es, Interrupts kurz
 * abzuschalten. irq_save() merkt sich, ob sie vorher an waren — so kann man
 * solche Abschnitte schachteln, ohne aus Versehen Interrupts einzuschalten.
 *
 *     uint64_t f = irq_save();  ... nichts darf dazwischenfunken ...  irq_restore(f);
 */
static inline uint64_t irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags) {
    if (flags & (1 << 9)) {     // IF war gesetzt
        __asm__ volatile ("sti" : : : "memory");
    }
}

static inline void irq_enable(void)  { __asm__ volatile ("sti" : : : "memory"); }
static inline void irq_disable(void) { __asm__ volatile ("cli" : : : "memory"); }
static inline bool irq_enabled(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    return flags & (1 << 9);
}
