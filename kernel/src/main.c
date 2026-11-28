#include <stddef.h>
#include <stdint.h>
#include "boot.h"
#include "console.h"
#include "cpu.h"
#include "gdt.h"
#include "idt.h"
#include "io.h"
#include "kprintf.h"
#include "kstring.h"
#include "panic.h"
#include "selftest.h"
#include "serial.h"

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
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return ANSI_YELLOW "Bootloader (später frei)" ANSI_RESET;
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: return ANSI_CYAN   "Kernel"          ANSI_RESET;
    case LIMINE_MEMMAP_FRAMEBUFFER:            return ANSI_MAGENTA "Framebuffer"    ANSI_RESET;
    case LIMINE_MEMMAP_RESERVED_MAPPED:        return ANSI_GRAY   "reserviert (gemappt)" ANSI_RESET;
    default:                                   return "?";
    }
}

static void print_memmap(void) {
    struct limine_memmap_response *mm = boot_memmap();
    uint64_t usable = 0, reclaimable = 0;
    char size[16];

    kprintf(ANSI_BOLD "Physischer Speicher" ANSI_RESET " (%lu Bereiche):\n", mm->entry_count);
    // "Größe" von Hand ausgerichtet: %10s zählt Bytes, und "ö" ist in UTF-8 zwei Bytes lang
    kprintf(ANSI_GRAY "  %-14s %-14s      Größe  %s" ANSI_RESET "\n", "Anfang", "Ende", "Typ");
    for (uint64_t i = 0; i < mm->entry_count; i++) {
        struct limine_memmap_entry *e = mm->entries[i];
        kprintf("  %#014lx %#014lx %10s  %s\n", e->base, e->base + e->length - 1,
                human_size(e->length, size, sizeof size), memmap_type_name(e->type));
        if (e->type == LIMINE_MEMMAP_USABLE) {
            usable += e->length;
        } else if (e->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE ||
                   e->type == LIMINE_MEMMAP_ACPI_RECLAIMABLE) {
            reclaimable += e->length;
        }
    }
    kprintf("  frei: " ANSI_GREEN "%s" ANSI_RESET, human_size(usable, size, sizeof size));
    kprintf(", später zurückholbar: " ANSI_YELLOW "%s" ANSI_RESET "\n",
            human_size(reclaimable, size, sizeof size));
}

__attribute__((noreturn)) void kmain(void) {
    serial_init();
    // GDT/IDT zuerst: ab hier landet jede CPU-Exception in unseren Handlern
    // (bis dahin gilt Limines IDT, und ein Fehler würde stumm neu starten).
    gdt_init();
    idt_init();

    struct limine_framebuffer *fb = boot_framebuffer();
    bool have_screen = console_init(fb);

    kprintf(ANSI_BOLD ANSI_MAGENTA "void" ANSI_RESET ANSI_GRAY " — ein Programm startet im Nichts\n\n" ANSI_RESET);

    boot_check();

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

    print_memmap();

    kprintf("\n" ANSI_BOLD "CPU" ANSI_RESET "\n");
    kprintf("  GDT          eigene, CS=%#04x, TSS=%#04x (Notfall-Stacks für #DF, NMI, #MC)\n",
            read_cs(), read_tr());
    kprintf("  IDT          256 Vektoren, Exceptions 0–31 abgefangen\n");

    char test[32];
    if (boot_cmdline_get("test", test, sizeof test)) {
        kprintf("\n");
        selftest_run(test);
    }

    kprintf("\n" ANSI_GREEN "Etappe 2 ok." ANSI_RESET " Nichts mehr zu tun — CPU wird angehalten.\n");
    halt_forever();
}
