#include <stddef.h>
#include <stdint.h>
#include "boot.h"
#include "console.h"
#include "cpu.h"
#include "explain.h"
#include "gdt.h"
#include "heap.h"
#include "idt.h"
#include "io.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "panic.h"
#include "pmm.h"
#include "selftest.h"
#include "serial.h"
#include "trace.h"
#include "vmm.h"

/* Bytes menschenlesbar: 640 KiB, 255 MiB, ... */
static const char *human_size(uint64_t bytes, char *buf, size_t size) {
    static const char *units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    int u = 0;
    uint64_t whole = bytes, rest = 0;
    while (whole >= 1024 && u < 4) {
        rest = whole % 1024;
        whole /= 1024;
        u++;
    }
    if (whole < 10 && rest != 0) {
        ksnprintf(buf, size, "%lu.%lu %s", whole, rest * 10 / 1024, units[u]);
    } else {
        ksnprintf(buf, size, "%lu %s", whole, units[u]);
    }
    return buf;
}

static const char *memmap_type_name(uint64_t type) {
    switch (type) {
    case LIMINE_MEMMAP_USABLE:                 return ANSI_GREEN  "frei"            ANSI_RESET;
    case LIMINE_MEMMAP_RESERVED:               return ANSI_GRAY   "reserviert"      ANSI_RESET;
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:       return ANSI_YELLOW "ACPI (später frei)" ANSI_RESET;
    case LIMINE_MEMMAP_ACPI_NVS:               return ANSI_GRAY   "ACPI NVS"        ANSI_RESET;
    case LIMINE_MEMMAP_BAD_MEMORY:             return ANSI_RED    "defekt"          ANSI_RESET;
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return ANSI_YELLOW "Bootloader"      ANSI_RESET;
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: return ANSI_CYAN   "Kernel"          ANSI_RESET;
    case LIMINE_MEMMAP_FRAMEBUFFER:            return ANSI_MAGENTA "Framebuffer"    ANSI_RESET;
    case LIMINE_MEMMAP_RESERVED_MAPPED:        return ANSI_GRAY   "reserviert (gemappt)" ANSI_RESET;
    default:                                   return "?";
    }
}

/* Die komplette Speicherkarte — nur mit "memmap=full" auf der Kommandozeile (sonst zu lang). */
static void print_memmap(void) {
    char size[16];
    kprintf(ANSI_BOLD "Speicherkarte" ANSI_RESET " (%lu Bereiche):\n", boot_memmap_count());
    kprintf(ANSI_GRAY "  %-14s %-14s %10s  %s" ANSI_RESET "\n", "Anfang", "Ende", "Größe", "Typ");
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *e = boot_memmap_entry(i);
        kprintf("  %#014lx %#014lx %10s  %s\n", e->base, e->base + e->length - 1,
                human_size(e->length, size, sizeof size), memmap_type_name(e->type));
    }
    kprintf("\n");
}

static void print_memory_status(uint64_t reclaimed) {
    char a[16], b[16], c[16];
    struct pmm_stats ps = pmm_stats();
    kprintf("  PMM          %s verwaltet, %s frei  (Bitmap, 1 Bit pro 4-KiB-Seite)\n",
            human_size(ps.total_pages * PAGE_SIZE, a, sizeof a),
            human_size(ps.free_pages * PAGE_SIZE, b, sizeof b));
    kprintf("               davon %s vom Bootloader zurückgeholt\n",
            human_size(reclaimed, c, sizeof c));
    kprintf("  Paging       eigene Tabellen, CR3=%p, W^X, Guard-Seiten unter allen Stacks\n",
            (void *)(read_cr3() & ~0xFFFULL));
}

__attribute__((noreturn)) void kmain(void) {
    // Allererstes: Rekorder starten und den Zustand sichern, in dem Limine die CPU übergibt.
    trace_init();
    serial_init();

    trace_phase(PH_ENTRY);
    TRACE(TC_BOOT, "_start: Limines Stack %#lx verlassen, kmain läuft", trace_entry_state()->rsp);

    // GDT/IDT zuerst: ab hier landet jede CPU-Exception in unseren Handlern
    // (Limine übergibt ohne IDT — bis dahin würde jeder Fehler zum Triple Fault
    // und der PC startete stumm neu).
    trace_phase(PH_GDT);
    gdt_init();
    trace_phase(PH_IDT);
    idt_init();

    // Alles von Limine kopieren, solange sein Speicher noch unangetastet ist.
    trace_phase(PH_BOOTINFO);
    boot_init();

    trace_phase(PH_CONSOLE);
    struct limine_framebuffer *fb = boot_framebuffer();
    bool have_screen = console_init(fb);
    if (have_screen) {
        TRACE(TC_BOOT, "Konsole: %lu x %lu Pixel, %lu x %lu Zeichen", fb->width, fb->height,
              fb->width / 8, fb->height / 16);
    }

    // Schritt-für-Schritt-Modus: die Phasen bis hierher liefen, bevor es einen
    // Bildschirm gab — ihre Seiten werden jetzt nachträglich gezeigt.
    explain_init();
    for (int p = PH_FIRMWARE; p <= PH_CONSOLE; p++) {
        explain_step(p);
    }

    kprintf(ANSI_BOLD ANSI_MAGENTA "void" ANSI_RESET ANSI_GRAY " — ein Programm startet im Nichts\n\n" ANSI_RESET);

    kprintf(ANSI_BOLD "Boot" ANSI_RESET "\n");
    kprintf("  Bootloader   %s %s, Firmware: %s\n", boot_loader_name(), boot_loader_version(),
            boot_firmware_name());
    kprintf("  Kernel       virtuell %p, physisch %p\n",
            (void *)boot_kernel_virt_base(), (void *)boot_kernel_phys_base());
    kprintf("  HHDM         %p  (physische Adresse + HHDM = virtuelle Adresse)\n",
            (void *)boot_hhdm_offset());
    if (have_screen) {
        kprintf("  Bildschirm   %lux%lu, %u bpp, %lu x %lu Zeichen\n",
                fb->width, fb->height, fb->bpp, fb->width / 8, fb->height / 16);
    } else {
        kprintf("  Bildschirm   " ANSI_YELLOW "keiner — nur serielle Ausgabe" ANSI_RESET "\n");
    }
    if (*boot_cmdline()) {
        kprintf("  Kommandozeile \"%s\"\n", boot_cmdline());
    }
    kprintf("\n");

    char opt[32];
    if (boot_cmdline_get("memmap", opt, sizeof opt) && strcmp(opt, "full") == 0) {
        print_memmap();
    }

    kprintf(ANSI_BOLD "CPU" ANSI_RESET "\n");
    kprintf("  GDT          eigene, CS=%#04x, TSS=%#04x (Notfall-Stacks für #DF, NMI, #MC)\n",
            read_cs(), read_tr());
    kprintf("  IDT          256 Vektoren, Exceptions 0–31 abgefangen\n\n");

    /*
     * Speicherverwaltung. Die Reihenfolge ist wichtig:
     *   1. PMM kennt nur die "freien" Bereiche — Bootloader-Speicher ist noch tabu.
     *   2. VMM baut eigene Seitentabellen und schaltet CR3 um. Limines Tabellen,
     *      sein Stack und seine Antworten werden ab jetzt nicht mehr benutzt.
     *   3. Erst jetzt darf der Bootloader-Speicher an den PMM zurück.
     *   4. Heap obendrauf.
     */
    trace_phase(PH_PMM);
    pmm_init();
    explain_step(PH_PMM);

    trace_phase(PH_VMM);
    vmm_init();
    explain_capture_vmm();
    explain_step(PH_VMM);       // jetzt noch: Limines Tabellen gibt es noch zum Vergleich

    trace_phase(PH_RECLAIM);
    uint64_t reclaimed = pmm_reclaim(LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE);
    explain_set_reclaimed(reclaimed);
    explain_step(PH_RECLAIM);

    trace_phase(PH_HEAP);
    heap_init();
    TRACE(TC_MEM, "Heap bereit: kleine Objekte in Slabs, große ab %#lx", (uint64_t)KHEAP_BASE);
    explain_step(PH_HEAP);

    trace_phase(PH_SELFTEST);
    kprintf(ANSI_BOLD "Speicher" ANSI_RESET "\n");
    print_memory_status(reclaimed);
    mm_selftest();
    TRACE(TC_TEST, "Speicher-Selbsttest bestanden");
    explain_step(PH_SELFTEST);

    trace_phase(PH_DONE);
    explain_step(PH_DONE);
    kprintf("  Trace        %lu Ereignisse aufgezeichnet (Boot-Eintrag \"void (Schritt für Schritt)\" zeigt alles)\n",
            (uint64_t)trace_count());

    if (boot_cmdline_get("test", opt, sizeof opt)) {
        kprintf("\n");
        selftest_run(opt);
    }

    // Trace für tools/trace.py (HTML-Viewer). Erst hier, damit ein Absturz im
    // Selbsttest oben noch selbst exportieren kann (mit "crashed": true).
    explain_export(false);

    kprintf("\n" ANSI_GREEN "Etappe 3 ok." ANSI_RESET " Nichts mehr zu tun — CPU wird angehalten.\n");
    halt_forever();
}
