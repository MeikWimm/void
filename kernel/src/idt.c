#include <stddef.h>
#include "idt.h"
#include "cpu.h"
#include "gdt.h"
#include "apic.h"
#include "exceptions.h"
#include "kprintf.h"
#include "trace.h"

/* Ein IDT-Eintrag ("Gate"), 16 Byte. Die Handler-Adresse ist auf drei Felder verteilt. */
struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;      // Code-Segment, in dem der Handler läuft
    uint8_t  ist;           // 0 = aktueller Stack, 1..7 = Stack aus dem TSS
    uint8_t  type_attr;     // 0x8E = present | Ring 0 | Interrupt Gate (Interrupts aus beim Eintritt)
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed));

struct idt_pointer {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

extern const uint64_t isr_stub_table[256];   // aus isr.S

static struct idt_entry idt[256];
static interrupt_handler handlers[256];

static void set_gate(uint8_t vector, uint64_t addr, uint8_t ist) {
    idt[vector] = (struct idt_entry){
        .offset_low  = addr & 0xFFFF,
        .selector    = GDT_KERNEL_CODE,
        .ist         = ist,
        .type_attr   = 0x8E,
        .offset_mid  = (addr >> 16) & 0xFFFF,
        .offset_high = addr >> 32,
    };
}

void idt_set_handler(uint8_t vector, interrupt_handler handler) {
    handlers[vector] = handler;
}

/* Wird von isr_common (isr.S) für jeden Interrupt aufgerufen. */
static uint64_t spurious_count;
static volatile uint32_t irq_depth;     // > 0: gerade in einem Handler für einen Hardware-Interrupt

bool in_interrupt(void) {
    return irq_depth > 0;
}

void interrupt_dispatch(struct interrupt_frame *frame) {
    uint64_t v = frame->vector;

    /*
     * Phantom-Interrupts: der Local APIC meldet manchmal einen Interrupt, der
     * sich beim Nachsehen schon wieder erledigt hat (Vektor 0xFF), und der alte,
     * maskierte PIC kann trotzdem "IRQ 7/15" melden (0xE7/0xEF). Für beide gibt
     * es keinen Interrupt "in Arbeit" — also KEIN EOI, sonst würden wir einen
     * anderen, echten Interrupt für erledigt erklären.
     */
    if (v == VEC_SPURIOUS || (v >= VEC_PIC_BASE && v < VEC_PIC_BASE + 16)) {
        spurious_count++;
        return;
    }

    interrupt_handler h = handlers[v];
    if (h != NULL) {
        if (v >= 32) {
            irq_depth++;
        }
        h(frame);
        if (v >= 32) {
            irq_depth--;
            lapic_eoi();    // Hardware-Interrupt erledigt: der Local APIC darf den nächsten schicken
        }
    } else if (v < 32) {
        // CR2 als Allererstes sichern: der nächste Page Fault überschreibt es.
        // Auch bei #DF (8): oft war der erste Fehler ein Page Fault, dessen
        // Adresse in CR2 steht — beim Stack-Überlauf der wichtigste Hinweis.
        uint64_t v = frame->vector;
        exception_fatal(frame, (v == 14 || v == 8) ? read_cr2() : 0);
    } else {
        // Unerwarteter Interrupt ohne Handler: melden und trotzdem quittieren,
        // sonst blockiert der Local APIC alle Interrupts gleicher oder niedrigerer Priorität.
        irq_depth++;        // die Warnung nur einreihen — ausgegeben wird außerhalb des Handlers
        kprintf("\x1b[33mWarnung:\x1b[0m unbehandelter Interrupt, Vektor %lu\n", frame->vector);
        irq_depth--;
        TRACE(TC_INT, "unbehandelter Interrupt, Vektor %#lx", v);
        lapic_eoi();
    }
}

void idt_init(void) {
    for (int v = 0; v < 256; v++) {
        uint8_t ist = 0;
        if (v == 8)  ist = IST_DOUBLE_FAULT;
        if (v == 2)  ist = IST_NMI;
        if (v == 18) ist = IST_MACHINE_CHECK;
        set_gate((uint8_t)v, isr_stub_table[v], ist);
    }

    struct idt_pointer ptr = { .limit = sizeof(idt) - 1, .base = (uint64_t)idt };
    __asm__ volatile ("lidt %0" : : "m"(ptr) : "memory");
    TRACE(TC_CPU, "IDT geladen bei %#lx: 256 Einträge, Stubs ab %#lx", (uint64_t)idt, isr_stub_table[0]);

    exceptions_init();
}

uint64_t idt_spurious_count(void) {
    return spurious_count;
}
