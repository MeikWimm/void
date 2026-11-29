#include "apic.h"
#include "acpi.h"
#include "cpu.h"
#include "io.h"
#include "mm.h"
#include "panic.h"
#include "trace.h"
#include "vmm.h"

static volatile uint32_t *lapic;    // MMIO-Fenster des Local APIC (ungecacht gemappt)
static struct apic_state state;

/* Alle I/O APICs aus der MADT; jeder ist für einen Bereich von GSI-Nummern zuständig. */
static struct {
    volatile uint32_t *mmio;
    uint32_t gsi_base, entries;
} ioapics[ACPI_MAX_IOAPICS];
static int nioapics;

#define MSR_APIC_BASE    0x1B
#define APIC_BASE_ENABLE (1ULL << 11)
#define APIC_BASE_X2APIC (1ULL << 10)

/* Geräteregister über die HHDM-Adresse ansprechen, aber ungecacht gemappt. */
static void *map_mmio(uint64_t phys) {
    uint64_t virt = (uint64_t)phys_to_virt(align_down(phys, PAGE_SIZE));
    uint64_t check, size;
    unsigned flags;
    if (virt >= KHEAP_BASE) {
        panic("apic: MMIO bei %#lx liegt außerhalb des HHDM-Bereichs", phys);
    }
    if (!vmm_translate(virt, &check)) {
        if (!vmm_map(virt, align_down(phys, PAGE_SIZE), VMM_WRITE | VMM_UC)) {
            panic("apic: MMIO bei %#lx nicht mappbar", phys);
        }
    } else if (vmm_lookup_in(vmm_root(), virt, &check, &flags, &size) && !(flags & VMM_UC)) {
        // Schon (gecacht) über die HHDM gemappt — meist gleicht das die Firmware über
        // die MTRRs aus, aber verlassen sollte man sich darauf nicht.
        TRACE(TC_INT, "Warnung: MMIO %#lx ist nicht ungecacht gemappt", phys);
    }
    return (void *)(virt + (phys & (PAGE_SIZE - 1)));
}

uint32_t lapic_read(uint32_t reg)              { return lapic[reg / 4]; }
void     lapic_write(uint32_t reg, uint32_t v) { lapic[reg / 4] = v; }
uint32_t lapic_id(void)                        { return lapic_read(LAPIC_ID) >> 24; }

void lapic_eoi(void) {
    if (lapic != NULL) {        // vor apic_init (Software-Interrupt im Selbsttest): nichts zu quittieren
        lapic_write(LAPIC_EOI, 0);
    }
}

/* I/O APIC: nur zwei Register direkt — IOREGSEL wählt, IOWIN liest/schreibt. */
static uint32_t ioapic_read(volatile uint32_t *io, uint32_t reg) {
    io[0] = reg;
    return io[4];
}

static void ioapic_write(volatile uint32_t *io, uint32_t reg, uint32_t v) {
    io[0] = reg;
    io[4] = v;
}

/*
 * Der alte PIC (zwei 8259-Chips): Er meldet sich nach dem Start auf den Vektoren
 * 8–15 — genau dort, wo die CPU ihre Exceptions hat. Ein Timer-Interrupt sähe
 * aus wie ein Double Fault. Deshalb: neu initialisieren (umlegen nach 0xE0) und
 * dann alle Leitungen maskieren.
 */
static void pic_disable(void) {
    outb(0x20, 0x11); outb(0xA0, 0x11);                 // ICW1: Initialisierung, ICW4 folgt
    outb(0x21, VEC_PIC_BASE); outb(0xA1, VEC_PIC_BASE + 8);  // ICW2: Vektor-Basis
    outb(0x21, 0x04); outb(0xA1, 0x02);                 // ICW3: Slave hängt an IRQ2
    outb(0x21, 0x01); outb(0xA1, 0x01);                 // ICW4: 8086-Modus
    outb(0x21, 0xFF); outb(0xA1, 0xFF);                 // alles maskieren
    state.pic_masked = true;
}

/*
 * Die zwei LINT-Eingänge des Local APIC. Im PC hängt an LINT0 der alte PIC ("ExtINT")
 * und an LINT1 die NMI-Leitung des Chipsatzes (Speicher- und Busfehler, Watchdogs).
 * Wer sie nicht einrichtet, verliert NMIs stillschweigend — der LVT-Eintrag ist nach
 * dem Einschalten maskiert. Welcher Eingang die NMIs bekommt, steht in der MADT
 * (Eintrag "Local APIC NMI"); fehlt der, gilt der PC-Standard LINT1.
 */
#define LVT_MASKED   (1u << 16)
#define LVT_NMI      (4u << 8)      // Zustellart NMI (Vektor wird ignoriert: immer 2)
#define LVT_LOW      (1u << 13)     // aktiv-low

static void lint_init(void) {
    const struct acpi_info *ai = acpi_info();
    uint32_t lvt[2] = { LVT_MASKED, LVT_MASKED };   // PIC an LINT0 brauchen wir nicht (maskiert)
    uint8_t uid = 0xFF;
    for (int i = 0; i < ai->ncpus; i++) {
        if (ai->cpu_apic_ids[i] == lapic_id()) {
            uid = ai->cpu_uids[i];
        }
    }
    for (int i = 0; i < ai->nnmis; i++) {
        const struct acpi_lapic_nmi *n = &ai->nmis[i];
        if (n->uid == 0xFF || n->uid == uid) {
            // NMIs sind immer flankengesteuert; nur die Polarität zählt
            lvt[n->lint] = LVT_NMI | ((n->flags & 3) == 3 ? LVT_LOW : 0);
            state.nmi_from_madt = true;
        }
    }
    if (!state.nmi_from_madt) {
        lvt[1] = LVT_NMI;
    }
    lapic_write(LAPIC_LVT_LINT0, lvt[0]);
    lapic_write(LAPIC_LVT_LINT1, lvt[1]);
    state.lint0 = lvt[0];
    state.lint1 = lvt[1];
    TRACE(TC_INT, "LINT0 = %#lx, LINT1 = %#lx (NMI-Eingang aus der MADT: %lu, sonst PC-Standard LINT1)",
          (uint64_t)lvt[0], (uint64_t)lvt[1], (uint64_t)state.nmi_from_madt);
}

static void lapic_init(void) {
    uint64_t base = rdmsr(MSR_APIC_BASE);
    /*
     * x2APIC: neuere Firmware übergibt den Local APIC manchmal im x2APIC-Modus.
     * Dann ist er nur noch über MSRs erreichbar, das MMIO-Fenster ist tot —
     * jeder Schreibzugriff ginge ins Leere (kein Timer, kein EOI). void spricht
     * (noch) nur MMIO: zurück in den xAPIC-Modus. Laut Intel geht das nur über
     * "ganz aus" (Bits 10 und 11 löschen) und dann "an" (Bit 11).
     */
    if (base & APIC_BASE_X2APIC) {
        wrmsr(MSR_APIC_BASE, base & ~(APIC_BASE_X2APIC | APIC_BASE_ENABLE));
        base = rdmsr(MSR_APIC_BASE);
        TRACE(TC_INT, "Local APIC war im x2APIC-Modus: zurück auf xAPIC (MMIO)");
    }
    if (!(base & APIC_BASE_ENABLE)) {
        wrmsr(MSR_APIC_BASE, base | APIC_BASE_ENABLE);
    }
    uint64_t phys = base & 0xFFFFFF000ULL;    // das MSR ist maßgeblich (die MADT kann veraltet sein)
    lapic = map_mmio(phys);
    state.lapic_phys = phys;

    lapic_write(LAPIC_TPR, 0);                          // alle Prioritäten annehmen
    lapic_write(LAPIC_LVT_TIMER, 1 << 16);              // Timer erst mal maskiert (timer.c)
    lapic_write(LAPIC_LVT_ERROR, 1 << 16);
    // SVR: Bit 8 = APIC an; unteres Byte = Vektor für Phantom-Interrupts
    lapic_write(LAPIC_SVR, (1 << 8) | VEC_SPURIOUS);
    lapic_eoi();                                        // evtl. Liegengebliebenes quittieren
    lint_init();

    state.lapic_id = lapic_id();
    state.lapic_version = lapic_read(LAPIC_VERSION);
    state.svr = lapic_read(LAPIC_SVR);
    TRACE(TC_INT, "Local APIC an: phys %#lx, ID %lu, Version %#lx, Phantom-Vektor %#lx",
          phys, (uint64_t)state.lapic_id, (uint64_t)(state.lapic_version & 0xFF), (uint64_t)VEC_SPURIOUS);
}

static void ioapic_init(void) {
    const struct acpi_info *ai = acpi_info();
    if (ai->nioapics == 0) {
        TRACE(TC_INT, "kein I/O APIC in der MADT — Geräte-Interrupts nicht verfügbar");
        return;
    }
    for (int k = 0; k < ai->nioapics; k++) {
        volatile uint32_t *io = map_mmio(ai->ioapics[k].phys);
        uint32_t entries = ((ioapic_read(io, 0x01) >> 16) & 0xFF) + 1;
        ioapics[nioapics].mmio = io;
        ioapics[nioapics].gsi_base = ai->ioapics[k].gsi_base;
        ioapics[nioapics].entries = entries;
        nioapics++;
        // Alle Leitungen maskieren, bis ein Treiber eine ausdrücklich freischaltet
        for (uint32_t i = 0; i < entries; i++) {
            ioapic_write(io, 0x10 + 2 * i, 1 << 16);
            ioapic_write(io, 0x11 + 2 * i, 0);
        }
        if (k == 0) {
            state.ioapic_phys = ai->ioapics[k].phys;
            state.ioapic_id = ioapic_read(io, 0x00) >> 24;
            state.ioapic_entries = entries;
        }
        TRACE(TC_INT, "I/O APIC an: phys %#lx, %lu Leitungen ab GSI %lu, alle maskiert",
              ai->ioapics[k].phys, (uint64_t)entries, (uint64_t)ai->ioapics[k].gsi_base);
    }
}

bool ioapic_route_isa(uint8_t irq, uint8_t vector) {
    uint16_t flags;
    uint32_t gsi = acpi_isa_to_gsi(irq, &flags);
    // den I/O APIC finden, in dessen Bereich die Leitung liegt
    volatile uint32_t *io = NULL;
    uint32_t pin = 0;
    for (int k = 0; k < nioapics; k++) {
        if (gsi >= ioapics[k].gsi_base && gsi - ioapics[k].gsi_base < ioapics[k].entries) {
            io = ioapics[k].mmio;
            pin = gsi - ioapics[k].gsi_base;
        }
    }
    if (io == NULL) {
        return false;
    }

    // Eintrag: Vektor, "fixed" an eine CPU (physische APIC-ID), Polarität und Trigger aus der MADT
    uint32_t lo = vector;
    if ((flags & 3) == 3) {
        lo |= 1 << 13;      // aktiv-low
    }
    if (((flags >> 2) & 3) == 3) {
        lo |= 1 << 15;      // pegelgesteuert
    }
    uint32_t hi = lapic_id() << 24;
    uint64_t f = irq_save();
    ioapic_write(io, 0x11 + 2 * pin, hi);
    ioapic_write(io, 0x10 + 2 * pin, lo);   // Bit 16 = 0: nicht mehr maskiert
    irq_restore(f);

    if (irq == 1) {
        state.kbd_irq = irq;
        state.kbd_gsi = gsi;
        state.kbd_vector = vector;
        state.kbd_redirection = ((uint64_t)hi << 32) | lo;
    }
    TRACE(TC_INT, "ISA-IRQ %lu -> GSI %lu -> Vektor %#lx (Eintrag %#lx)", (uint64_t)irq, (uint64_t)gsi,
          (uint64_t)vector, ((uint64_t)hi << 32) | lo);
    return true;
}

void apic_init(void) {
    pic_disable();
    TRACE(TC_INT, "alter 8259-PIC auf Vektor %#lx umgelegt und komplett maskiert", (uint64_t)VEC_PIC_BASE);
    lapic_init();
    ioapic_init();
}

const struct apic_state *apic_state(void) {
    return &state;
}
