#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * ACPI — die Hardware-Beschreibung, die die Firmware im Speicher hinterlässt.
 *
 * Einstieg ist die RSDP (von Limine geliefert). Sie zeigt auf eine Liste aller
 * Tabellen (XSDT, bei altem ACPI 1.0 die RSDT). Jede Tabelle beginnt mit einem
 * 36-Byte-Kopf: 4 Buchstaben Signatur, Länge, Prüfsumme, Hersteller ...
 *
 * void braucht davon vorerst nur die MADT ("APIC"): welche CPUs es gibt, wo
 * die Interrupt-Controller liegen, und welche alten ISA-Interrupts (Tastatur,
 * Timer) auf andere Leitungen umgebogen sind.
 */

#define ACPI_MAX_TABLES  32
#define ACPI_MAX_IOAPICS 4
#define ACPI_MAX_ISOS    16

struct acpi_ioapic {
    uint8_t  id;
    uint64_t phys;          // MMIO-Adresse
    uint32_t gsi_base;      // erste "Global System Interrupt"-Nummer dieses I/O APICs
};

/* Interrupt Source Override: ISA-IRQ `irq` kommt in Wahrheit auf Leitung `gsi` an. */
struct acpi_iso {
    uint8_t  irq;
    uint32_t gsi;
    uint16_t flags;         // Polarität (Bits 0–1) und Trigger-Art (Bits 2–3)
};

/* Local APIC NMI: an welchem LINT-Eingang welcher CPU kommen NMIs an? (uid 0xFF = alle CPUs) */
struct acpi_lapic_nmi {
    uint8_t  uid;           // ACPI-Prozessor-ID
    uint8_t  lint;          // 0 oder 1
    uint16_t flags;         // Polarität (Bits 0–1) und Trigger-Art (Bits 2–3), wie bei den Overrides
};
#define ACPI_MAX_NMIS 8

struct acpi_info {
    bool     present;
    uint8_t  revision;              // 0 = ACPI 1.0 (RSDT), sonst XSDT
    char     oem[7];
    uint64_t rsdp_phys;
    int      ntables;
    char     tables[ACPI_MAX_TABLES][5];   // Signaturen, z. B. "FACP", "APIC", "HPET"

    // aus der MADT
    bool     have_madt;
    uint64_t lapic_phys;
    int      ncpus;
    uint8_t  cpu_apic_ids[16];
    uint8_t  cpu_uids[16];          // ACPI-Prozessor-ID zu cpu_apic_ids[i]
    int      nnmis;
    struct acpi_lapic_nmi nmis[ACPI_MAX_NMIS];
    int      nioapics;
    struct acpi_ioapic ioapics[ACPI_MAX_IOAPICS];
    int      nisos;
    struct acpi_iso isos[ACPI_MAX_ISOS];
    bool     has_8259;              // MADT-Flag: alter PIC ist vorhanden
};

void acpi_init(void);
const struct acpi_info *acpi_info(void);

/* GSI und Flags für einen ISA-IRQ (berücksichtigt Overrides). */
uint32_t acpi_isa_to_gsi(uint8_t irq, uint16_t *flags);
