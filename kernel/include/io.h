#pragma once
#include <stdint.h>

/*
 * Port-I/O: x86 hat neben dem normalen Speicher einen zweiten, 64K großen
 * Adressraum für Geräte ("I/O-Ports"). Alte Hardware wie die serielle
 * Schnittstelle, der PIC oder die PS/2-Tastatur spricht man darüber an.
 */

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port) : "memory");
    return ret;
}

/* Interrupts aus, CPU anhalten — für immer. */
__attribute__((noreturn)) static inline void halt_forever(void) {
    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}
