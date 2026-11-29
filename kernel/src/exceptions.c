#include <stdint.h>
#include "exceptions.h"
#include "console.h"
#include "cpu.h"
#include "io.h"
#include "kprintf.h"
#include "panic.h"
#include "vmm.h"
#include "trace.h"

static const char *const names[32] = {
    [0]  = "Division durch 0 (#DE)",
    [1]  = "Debug (#DB)",
    [2]  = "Non-Maskable Interrupt (NMI)",
    [3]  = "Breakpoint (#BP)",
    [4]  = "Overflow (#OF)",
    [5]  = "Bound Range Exceeded (#BR)",
    [6]  = "Ungültiger Befehl (#UD)",
    [7]  = "FPU nicht verfügbar (#NM)",
    [8]  = "Double Fault (#DF)",
    [9]  = "Coprocessor Segment Overrun",
    [10] = "Ungültiges TSS (#TS)",
    [11] = "Segment nicht vorhanden (#NP)",
    [12] = "Stack-Segment-Fehler (#SS)",
    [13] = "General Protection Fault (#GP)",
    [14] = "Page Fault (#PF)",
    [16] = "x87-Gleitkommafehler (#MF)",
    [17] = "Alignment Check (#AC)",
    [18] = "Machine Check (#MC)",
    [19] = "SIMD-Gleitkommafehler (#XM)",
    [20] = "Virtualisierungs-Exception (#VE)",
    [21] = "Control Protection (#CP)",
    [28] = "Hypervisor Injection (#HV)",
    [29] = "VMM Communication (#VC)",
    [30] = "Security Exception (#SX)",
};

/* Page Fault: Fehlercode-Bits und CR2 sagen genau, was schiefging. */
static void explain_page_fault(uint64_t err, uint64_t addr) {
    kprintf("  Zugriff auf %p: ", (void *)addr);
    kprintf("%s, ", (err & (1 << 4)) ? "Befehl holen" : (err & (1 << 1)) ? "schreiben" : "lesen");
    kprintf("%s", (err & (1 << 0)) ? "Seite vorhanden, aber Zugriff verboten"
                                   : "Seite nicht gemappt");
    if (err & (1 << 3)) {
        kprintf(", reserviertes Bit in Seitentabelle gesetzt");
    }
    if (addr < 0x1000) {
        kprintf(ANSI_YELLOW "  <- sieht aus wie ein NULL-Zeiger" ANSI_RESET);
    }
    kprintf("\n");
    const char *guard = vmm_guard_name(addr);
    if (guard != NULL) {
        kprintf(ANSI_YELLOW "  Stack-Überlauf:" ANSI_RESET " Zugriff auf die Guard-Seite von \"%s\"\n", guard);
    }
    vmm_explain(addr);
}

/* #GP, #TS, #NP, #SS: Fehlercode verweist (falls != 0) auf ein Segment/IDT-Eintrag. */
static void explain_selector_error(uint64_t err) {
    if (err == 0) {
        kprintf("  Fehlercode 0 — typische Ursachen: nicht-kanonische Adresse, privilegierter Befehl\n");
        return;
    }
    static const char *const tables[] = { "GDT", "IDT", "LDT", "IDT" };
    kprintf("  Fehlercode %#lx: %s-Eintrag %lu%s\n", err, tables[(err >> 1) & 3], (err >> 3) & 0x1FFF,
            (err & 1) ? " (extern ausgelöst)" : "");
}

static void dump_registers(const struct interrupt_frame *f, uint64_t cr2) {
    kprintf(ANSI_GRAY);
    kprintf("  RIP %016lx  RSP %016lx  RFL %016lx\n", f->rip, f->rsp, f->rflags);
    kprintf("  RAX %016lx  RBX %016lx  RCX %016lx  RDX %016lx\n", f->rax, f->rbx, f->rcx, f->rdx);
    kprintf("  RSI %016lx  RDI %016lx  RBP %016lx  R8  %016lx\n", f->rsi, f->rdi, f->rbp, f->r8);
    kprintf("  R9  %016lx  R10 %016lx  R11 %016lx  R12 %016lx\n", f->r9, f->r10, f->r11, f->r12);
    kprintf("  R13 %016lx  R14 %016lx  R15 %016lx\n", f->r13, f->r14, f->r15);
    // cs/ss: die CPU pusht 8 Byte, aber nur die unteren 16 Bit sind definiert
    kprintf("  CS  %04lx  SS %04lx  CR0 %08lx  CR2 %016lx  CR3 %016lx  CR4 %08lx\n",
            f->cs & 0xFFFF, f->ss & 0xFFFF, read_cr0(), cr2, read_cr3(), read_cr4());
    kprintf(ANSI_RESET);
}

void exception_fatal(struct interrupt_frame *f, uint64_t cr2) {
    const char *name = (f->vector < 32 && names[f->vector]) ? names[f->vector] : "reserviert";
    TRACE(TC_ERR, "Exception Vektor %lu bei RIP %#lx (Fehlercode %#lx, CR2 %#lx)",
          f->vector, f->rip, f->error_code, cr2);
    if (!panic_enter(name, f->rip)) {
        halt_forever();
    }

    kprintf("\n" ANSI_BOLD "\x1b[41m" " CPU-EXCEPTION " ANSI_RESET " " ANSI_RED "%s" ANSI_RESET
            " (Vektor %lu)\n", name, f->vector);

    switch (f->vector) {
    case 8: {
        kprintf("  Ein Fehler trat auf, während die CPU eine andere Exception ausliefern wollte.\n"
                "  Läuft auf eigenem IST-Stack; RIP ist laut Intel-Handbuch hier nicht verlässlich.\n");
        // Lag der letzte Page Fault in einer Guard-Seite? Dann ist der Fall klar.
        const char *guard = vmm_guard_name(cr2);
        if (guard != NULL) {
            kprintf(ANSI_YELLOW "  Stack \"%s\" übergelaufen:" ANSI_RESET
                    " letzter Page Fault bei %p (Guard-Seite)\n", guard, (void *)cr2);
        } else {
            kprintf("  Häufigste Ursache: Stack-Überlauf. Letzte Page-Fault-Adresse (CR2): %p\n",
                    (void *)cr2);
        }
        break;
    }
    case 2: {
        // Grund steht (beim PC) in "System Control Port B": Bit 7 = Speicher-/Busfehler, Bit 6 = I/O-Kanal
        uint8_t b = inb(0x61);
        kprintf("  Ein NMI kommt von außen (LINT-Eingang des Local APIC): Speicher- oder Busfehler, ein Watchdog —\n"
                "  oder in QEMU der Monitor-Befehl \"nmi\". Port 0x61 = %#04x%s%s. void hält an.\n", b,
                (b & 0x80) ? ", Speicher-/Busfehler (SERR#)" : "", (b & 0x40) ? ", I/O-Kanalfehler (IOCHK#)" : "");
        break;
    }
    case 14:
        explain_page_fault(f->error_code, cr2);
        break;
    case 10: case 11: case 12: case 13:
        explain_selector_error(f->error_code);
        break;
    default:
        if (f->error_code != 0) {
            kprintf("  Fehlercode %#lx\n", f->error_code);
        }
    }
    kprintf("  ausgelöst bei RIP %p\n", (void *)f->rip);

    dump_registers(f, cr2);
    // RIP zeigt hier auf den fehlerhaften Befehl selbst — kein "- 1" nötig.
    stack_trace_fault(f->rip, f->rbp, f->rsp);
    panic_halt();
}

/*
 * int3: Ein "Breakpoint" ist ein Trap — RIP zeigt schon auf den Befehl danach,
 * wir können einfach weitermachen. (Wo genau der Breakpoint stand, ist nicht
 * eindeutig: "int3" ist 1 Byte lang, "int 3" 2 Byte.)
 */
static void breakpoint_handler(struct interrupt_frame *f) {
    kprintf(ANSI_CYAN "Breakpoint" ANSI_RESET ", weiter bei %p\n", (void *)f->rip);
}

void exceptions_init(void) {
    idt_set_handler(3, breakpoint_handler);

    // Machine Checks (Hardwarefehler, z. B. defekter RAM) einschalten. Ohne
    // CR4.MCE schaltet die CPU bei so einem Fehler einfach ab, statt Vektor 18
    // auszulösen — dann bekämen wir nie eine Meldung.
    write_cr4(read_cr4() | CR4_MCE);
}
