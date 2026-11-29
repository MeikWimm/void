#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Interrupt-Controller.
 *
 * Wie ein Geräte-Interrupt (z. B. Tastendruck) bei uns ankommt:
 *
 *   Tastatur --IRQ1--> I/O APIC --Nachricht--> Local APIC --> CPU --> IDT[Vektor] --> isr.S --> Handler
 *                      (Tabelle: Leitung ->     (pro CPU; nimmt an,                         |
 *                       Vektor + Ziel-CPU)        hält bis zum EOI weitere zurück)  <-- EOI--+
 *
 * Der alte 8259-PIC aus dem IBM-PC wird nur noch umgelegt und stummgeschaltet.
 */

/* Vektoren (IDT-Einträge), die void benutzt */
#define VEC_IRQ_BASE     0x20    // I/O-APIC-Leitungen: GSI n -> Vektor 0x20 + n
#define VEC_KEYBOARD     0x21    // ISA-IRQ 1
#define VEC_TIMER        0x40    // Local-APIC-Timer
#define VEC_PIC_BASE     0xE0    // umgelegter alter PIC (alle maskiert; kommt nur als "spurious")
#define VEC_SPURIOUS     0xFF    // Local APIC: Phantom-Interrupt, kein EOI

void     apic_init(void);                    // PIC aus, Local APIC und I/O APIC an
void     lapic_eoi(void);                    // "Interrupt erledigt" — sonst kommt keiner mehr
uint32_t lapic_id(void);
uint32_t lapic_read(uint32_t reg);
void     lapic_write(uint32_t reg, uint32_t value);

/* ISA-IRQ (0–15) über den I/O APIC auf einen Vektor dieser CPU leiten und freischalten. */
bool     ioapic_route_isa(uint8_t irq, uint8_t vector);

/* Für Schritt-Modus und Viewer */
struct apic_state {
    uint64_t lapic_phys, ioapic_phys;
    uint32_t lapic_id, lapic_version, svr;
    uint32_t ioapic_id, ioapic_entries;
    bool     pic_masked;
    uint8_t  kbd_irq, kbd_vector;
    uint32_t kbd_gsi;
    uint64_t kbd_redirection;       // roher Eintrag in der I/O-APIC-Tabelle
    uint32_t lint0, lint1;          // LVT-Einträge der beiden LINT-Eingänge
    bool     nmi_from_madt;         // NMI-Eingang laut MADT (sonst: PC-Standard LINT1)
};
const struct apic_state *apic_state(void);

/* Local-APIC-Register (Offsets) */
#define LAPIC_ID        0x020
#define LAPIC_VERSION   0x030
#define LAPIC_TPR       0x080
#define LAPIC_EOI       0x0B0
#define LAPIC_SVR       0x0F0
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
#define LAPIC_LVT_ERROR 0x370
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR  0x390
#define LAPIC_TIMER_DIV  0x3E0
