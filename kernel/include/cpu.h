#pragma once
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
