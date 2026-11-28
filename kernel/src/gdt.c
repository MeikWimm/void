#include <stdint.h>
#include "gdt.h"
#include "panic.h"
#include "trace.h"

/*
 * TSS — Task State Segment.
 *
 * Ursprünglich für Hardware-Taskwechsel gedacht; im 64-Bit-Modus ist davon
 * nur eine Tabelle von Stack-Zeigern übrig:
 *   rsp[0..2]  Stack beim Wechsel in Ring 0..2 (brauchen wir nicht: kein Ring 3)
 *   ist[0..6]  "Interrupt Stack Table": Ein IDT-Eintrag kann sagen "benutze
 *              immer IST-Stack n". Wichtig für Fehler, bei denen der aktuelle
 *              Stack selbst kaputt sein könnte (Double Fault, NMI, Machine Check).
 */
struct tss {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

struct gdt_pointer {
    uint16_t limit;     // Größe der Tabelle in Bytes - 1
    uint64_t base;      // virtuelle Adresse der Tabelle
} __attribute__((packed));

/*
 * Boot-IST-Stacks: nur bis vmm_init() eigene Stacks mit Guard-Seiten anlegt
 * (gdt_set_ist). Bis dahin müssen sie nur eine Fehlermeldung tragen können.
 */
#define IST_BOOT_STACK_SIZE (8 * 1024)

static struct tss tss;
static uint8_t ist_stacks[3][IST_BOOT_STACK_SIZE] __attribute__((aligned(16)));

/*
 * Ein Segment-Deskriptor ist 8 Byte groß, mit historisch zerstückelten Feldern.
 * Für Code und Daten im 64-Bit-Modus zählen nur noch wenige Bits:
 *   Access-Byte (Bit 40–47): 0x9B = present | Ring 0 | Code | ausführbar | lesbar | accessed
 *                            0x93 = present | Ring 0 | Daten | beschreibbar | accessed
 *   (Ist "accessed" nicht gesetzt, schreibt die CPU es beim Laden selbst in die
 *   GDT — das würde scheitern, sobald die GDT einmal schreibgeschützt ist.)
 *   Flags (Bit 52–55):       0xA  = Granularity 4K | Long Mode (64-Bit-Code)
 *                            0xC  = Granularity 4K | 32-Bit (für Daten egal)
 */
static uint64_t gdt[5] = {
    [0] = 0,                        // Null-Deskriptor (Pflicht)
    [1] = 0x00AF9B000000FFFFULL,    // 0x08: Kernel-Code, 64 Bit
    [2] = 0x00CF93000000FFFFULL,    // 0x10: Kernel-Daten
    // [3], [4]: TSS-Deskriptor — im Long Mode 16 Byte groß, wird zur Laufzeit gefüllt
};

static void set_tss_descriptor(void) {
    uint64_t base  = (uint64_t)&tss;
    uint64_t limit = sizeof(tss) - 1;

    gdt[3] = (limit & 0xFFFF)
           | ((base & 0xFFFFFF) << 16)
           | (0x89ULL << 40)                    // present | Typ 9 = 64-Bit-TSS (verfügbar)
           | (((limit >> 16) & 0xF) << 48)
           | (((base >> 24) & 0xFF) << 56);
    gdt[4] = base >> 32;
}

void gdt_init(void) {
    for (int i = 0; i < 3; i++) {
        tss.ist[i] = (uint64_t)&ist_stacks[i][IST_BOOT_STACK_SIZE];  // Stacks wachsen nach unten
        stack_register(&ist_stacks[i][0], &ist_stacks[i][IST_BOOT_STACK_SIZE]);
    }
    tss.iomap_base = sizeof(tss);   // keine I/O-Permission-Bitmap
    set_tss_descriptor();

    struct gdt_pointer ptr = { .limit = sizeof(gdt) - 1, .base = (uint64_t)gdt };
    __asm__ volatile ("lgdt %0" : : "m"(ptr) : "memory");

    /*
     * Neue GDT geladen — aber die Segmentregister enthalten noch die alten
     * Werte. CS kann man nicht mit mov setzen; der Trick ist ein "far return":
     * Selektor und Zieladresse auf den Stack, dann lretq.
     */
    __asm__ volatile (
        "pushq %[code]\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n"
        "1:\n\t"
        "movw %[data], %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"
        "xorw %%ax, %%ax\n\t"
        "movw %%ax, %%fs\n\t"
        "movw %%ax, %%gs\n\t"
        :
        : [code] "i"(GDT_KERNEL_CODE), [data] "i"(GDT_KERNEL_DATA)
        : "rax", "memory");

    // Task Register laden: sagt der CPU, wo das TSS steht.
    __asm__ volatile ("ltr %w0" : : "r"((uint16_t)GDT_TSS) : "memory");
    TRACE(TC_CPU, "GDT geladen bei %#lx: Code 0x08, Daten 0x10, TSS 0x18", (uint64_t)gdt);
    TRACE(TC_CPU, "TSS: 3 Notfall-Stacks (IST) für #DF, NMI, #MC ab %#lx", (uint64_t)&ist_stacks[0][0]);
}

void gdt_set_ist(int ist, void *stack_top) {
    // Die CPU liest tss.ist[] bei jedem Interrupt neu — einfach eintragen genügt.
    tss.ist[ist - 1] = (uint64_t)stack_top;
}
