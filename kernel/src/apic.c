#include "apic.h"
#include "acpi.h"
#include "cpu.h"
#include "io.h"
#include "mm.h"
#include "panic.h"
#include "trace.h"
#include "vmm.h"

static volatile uint32_t *lapic;    // MMIO-Fenster des Local APIC (ungecacht gemappt)
static volatile uint32_t *ioapic;
static uint32_t ioapic_gsi_base;
static struct apic_state state;

#define MSR_APIC_BASE   0x1B
#define APIC_BASE_ENABLE (1ULL << 11)

/* Geräteregister über die HHDM-Adresse ansprechen, aber ungecacht gemappt. */
static void *map_mmio(uint64_t phys) {
    uint64_t virt = (uint64_t)phys_to_virt(align_down(phys, PAGE_SIZE));
    uint64_t check;
    if (!vmm_translate(virt, &check)) {
        if (!vmm_map(virt, align_down(phys, PAGE_SIZE), VMM_WRITE | VMM_UC)) {
            panic("apic: MMIO bei %#lx nicht mappbar", phys);
        }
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
static uint32_t ioapic_read(uint32_t reg) {
    ioapic[0] = reg;
    return ioapic[4];
}

static void ioapic_write(uint32_t reg, uint32_t v) {
    ioapic[0] = reg;
    ioapic[4] = v;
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

static void lapic_init(void) {
    const struct acpi_info *ai = acpi_info();
    uint64_t base = rdmsr(MSR_APIC_BASE);
    uint64_t phys = ai->have_madt ? ai->lapic_phys : (base & ~0xFFFULL);
    if (!(base & APIC_BASE_ENABLE)) {
        wrmsr(MSR_APIC_BASE, base | APIC_BASE_ENABLE);
    }
    lapic = map_mmio(phys);
    state.lapic_phys = phys;

    lapic_write(LAPIC_TPR, 0);                          // alle Prioritäten annehmen
    lapic_write(LAPIC_LVT_TIMER, 1 << 16);              // Timer erst mal maskiert (timer.c)
    lapic_write(LAPIC_LVT_ERROR, 1 << 16);
    // SVR: Bit 8 = APIC an; unteres Byte = Vektor für Phantom-Interrupts
    lapic_write(LAPIC_SVR, (1 << 8) | VEC_SPURIOUS);
    lapic_eoi();                                        // evtl. Liegengebliebenes quittieren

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
    ioapic = map_mmio(ai->ioapics[0].phys);
    ioapic_gsi_base = ai->ioapics[0].gsi_base;
    state.ioapic_phys = ai->ioapics[0].phys;
    state.ioapic_id = ioapic_read(0x00) >> 24;
    state.ioapic_entries = ((ioapic_read(0x01) >> 16) & 0xFF) + 1;

    // Alle Leitungen maskieren, bis jemand sie ausdrücklich freischaltet
    for (uint32_t i = 0; i < state.ioapic_entries; i++) {
        ioapic_write(0x10 + 2 * i, 1 << 16);
        ioapic_write(0x11 + 2 * i, 0);
    }
    TRACE(TC_INT, "I/O APIC an: phys %#lx, %lu Leitungen ab GSI %lu, alle maskiert",
          state.ioapic_phys, (uint64_t)state.ioapic_entries, (uint64_t)ioapic_gsi_base);
}

bool ioapic_route_isa(uint8_t irq, uint8_t vector) {
    if (ioapic == NULL) {
        return false;
    }
    uint16_t flags;
    uint32_t gsi = acpi_isa_to_gsi(irq, &flags);
    if (gsi < ioapic_gsi_base || gsi - ioapic_gsi_base >= state.ioapic_entries) {
        return false;
    }
    uint32_t pin = gsi - ioapic_gsi_base;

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
    ioapic_write(0x11 + 2 * pin, hi);
    ioapic_write(0x10 + 2 * pin, lo);   // Bit 16 = 0: nicht mehr maskiert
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
