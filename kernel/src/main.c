#include "net.h"
#include "nic.h"
#include "gfx.h"
#include "term.h"
#include "mouse.h"
#include <stddef.h>
#include <stdint.h>
#include "acpi.h"
#include "apic.h"
#include "boot.h"
#include "console.h"
#include "cpu.h"
#include "explain.h"
#include "gdt.h"
#include "heap.h"
#include "idt.h"
#include "io.h"
#include "keyboard.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "panic.h"
#include "pmm.h"
#include "selftest.h"
#include "serial.h"
#include "timer.h"
#include "trace.h"
#include "vmboot.h"
#include "bank.h"
#include "cap.h"
#include "task.h"
#include "vmm.h"
#include "event.h"
#include "input.h"
#include "pci.h"
#include "blk.h"
#include "disk.h"
#include "ckpt.h"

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

/* Etappe 14: was am PCI-Bus hängt, und die Platten */
static void print_devices(void) {
    kprintf("  PCI          %u Gerät(e):", pci_count());
    for (uint32_t i = 0; i < pci_count(); i++) {
        const struct pci_device *d = pci_get(i);
        kprintf("%s %s", i == 0 ? "" : ",", d->driver ? d->driver : pci_class_name(d));
    }
    kprintf("\n");
    // Etappe 19: die Netzkarte
    if (net_present()) {
        const uint8_t *m = net_mac();
        kprintf("  Netzkarte    virtio-net, MAC %02x:%02x:%02x:%02x:%02x:%02x, %s\n", m[0], m[1], m[2], m[3], m[4], m[5],
                net_uses_msix() ? "Interrupt über MSI-X" : "ohne Interrupt (abgefragt)");
    } else {
        kprintf("  Netzkarte    %s\n", net_init_error() ? net_init_error() : "keine (virtio-net nicht gefunden)");
    }
    // Etappe 20: der Zeiger
    if (kobj_mouse() != NULL) {
        const struct mouse_stats *ms = mouse_stats();
        kprintf("  Zeiger       virtio-tablet, Achsen 0..%d × 0..%d, %s\n", ms->abs_max_x, ms->abs_max_y,
                ms->msix ? "Interrupt über MSI-X" : "ohne Interrupt (abgefragt)");
    } else {
        kprintf("  Zeiger       %s\n", mouse_init_error() ? mouse_init_error() : "keiner (virtio-tablet nicht gefunden)");
    }
    if (blk_count() == 0) {
        kprintf("  Platte       %s\n", blk_init_error() ? blk_init_error() : "keine (virtio-blk nicht gefunden)");
        return;
    }
    for (uint32_t i = 0; i < blk_count(); i++) {
        struct blk_dev *b = blk_get(i);
        char size[16];
        kprintf("  Platte %u     virtio-blk, %s (%lu Sektoren à 512 Byte)%s, %s\n", i,
                human_size(blk_sectors(b) * 512, size, sizeof size), blk_sectors(b),
                blk_readonly(b) ? ", schreibgeschützt" : "",
                blk_uses_msix(b) ? "Interrupt über MSI-X" : "ohne Interrupt (abgefragt)");
    }
}

/*
 * Kleine Eingabe-Schleife, bis es eine Shell gibt (Etappe 9): Zeichen von der
 * Tastatur (Interrupt) und vom Terminal (seriell, abgefragt) anzeigen. Zwischen
 * zwei Eingaben schläft die CPU mit hlt — der Timer weckt sie 100-mal pro Sekunde.
 */
__attribute__((noreturn)) static void echo_loop(void) {
    size_t len = 0;
    kprintf(ANSI_MAGENTA "> " ANSI_RESET);
    for (;;) {
        int32_t c = input_getc();      // Tastatur und Terminal, schon zu Zeichen zusammengesetzt
        if (c < 0) {
            kprintf_flush();
            __asm__ volatile ("hlt");
            continue;
        }
        if (c == '\n') {
            uint64_t us = timer_now_us();
            kprintf(ANSI_GRAY "\n  [%lu.%03lu s] %lu Zeichen, %lu Tastatur-Interrupts bisher" ANSI_RESET "\n"
                    ANSI_MAGENTA "> " ANSI_RESET, us / 1000000, us / 1000 % 1000, (uint64_t)len, keyboard_irqs());
            len = 0;
        } else if (c == '\b') {
            if (len > 0) {
                kprintf("\b \b");
                len--;
            }
        } else if (c >= 0x20 && c < 0x110000) {
            char u[5];
            utf8_encode((uint32_t)c, u);
            kprintf("%s", u);
            len++;
        }
    }
}

/*
 * Den ersten Task starten — der einzige, den der Kernel selbst erzeugt. Er bekommt
 * Konsole, Uhr und Katalog; alles Weitere startet er selbst (ohne fork: mit spawn).
 */
static enum task_state run_world(int id);

/* Rechte auf die Platte: alles, außer sie ist schreibgeschützt */
static uint32_t disk_rights(void) {
    return blk_readonly(blk_get(0)) ? CAP_R_READ | CAP_R_TRANSFER : CAP_R_ALL;
}

/* shell: die erste Shell — sie bekommt zusätzlich Strg+C, die Taskliste und die Platte (Platz 3–5).
   disk: Platte in Platz 3 (für das Vorführprogramm beim Start). */
/* extra: ein Objekt für Platz 3 (Vorführungen: Platte, Netzkarte, Bildschirm) mit diesen Rechten */
static enum task_state run_first_task(const char *name, uint32_t console_rights, bool interrupt, struct kobj *extra,
                                       uint32_t extra_rights, bool bank) {
    char err[128];
    struct kobj *prog = program_open(name, err, sizeof err);
    if (prog == NULL) {
        kprintf(ANSI_YELLOW "  lässt sich nicht starten: %s" ANSI_RESET "\n", err);
        return TASK_FREE;
    }
    kobj_get(prog);
    struct task *t = task_create(prog, 0);
    kobj_put(prog);         // der Task hält jetzt selbst einen Verweis
    if (t == NULL) {
        kprintf(ANSI_YELLOW "  %s: kein Platz für einen Task" ANSI_RESET "\n", name);
        return TASK_FREE;
    }
    int id = t->id;
    // Etappe 17: die ersten Tasks bezahlen aus der Wurzel-Bank (alles, was sie anlegen, ebenso)
    bank_charge(task_charge(t), kobj_bank_root(), bank_task_bytes(t->vm->mem_size), NULL, NULL, t);
    cap_grant(&t->vm->caps, 0, kobj_console(), console_rights);
    cap_grant(&t->vm->caps, 1, kobj_clock(), CAP_R_READ | CAP_R_TRANSFER);
    cap_grant(&t->vm->caps, 2, kobj_catalog(), CAP_R_READ | CAP_R_TRANSFER);
    if (interrupt) {
        // Etappe 12: Strg+C — nur lesen (notify), NICHT weitergeben: es gibt genau einen Zuhörer
        cap_grant(&t->vm->caps, 3, kobj_interrupt(), CAP_R_READ);
        // Etappe 12.5: alle Tasks ansehen (ps) — ebenfalls nur lesen, nicht weitergeben
        cap_grant(&t->vm->caps, 4, kobj_tasklist(), CAP_R_READ);
        // Etappe 14: die Platte — mit Weitergaberecht: die Shell verteilt sie (run ... +platte)
        // Etappe 15: nur der Ausschnitt für Programme — der Rest der Platte gehört den Sicherungen
        if (kobj_disk(0) != NULL) {
            cap_grant(&t->vm->caps, 5, kobj_disk_user(), disk_rights());
        }
        // Etappe 15: die Sicherung (Befehl sichern) — lesen und schreiben, nicht weitergeben
        if (ckpt_available()) {
            cap_grant(&t->vm->caps, 6, kobj_checkpoint(), CAP_R_READ | CAP_R_WRITE);
        }
        // Etappe 17: die Wurzel-Bank — die Shell gibt jedem Job eine Unter-Bank daraus (nicht weitergeben)
        cap_grant(&t->vm->caps, 7, kobj_bank_root(), CAP_R_READ | CAP_R_WRITE);
        // Etappe 19: die Netzkarte — die Shell reicht sie an den Netz-Dienst weiter (programs/netz.vl),
        // niemand sonst bekommt sie: alle anderen reden mit dem Dienst, nicht mit der Karte
        if (kobj_nic() != NULL) {
            cap_grant(&t->vm->caps, 8, kobj_nic(), CAP_R_ALL);
        }
        // Etappe 20: Bildschirm und Zeiger — die Shell gibt sie dem Fenster-Dienst (Befehl desktop).
        // Etappe 20b: dazu die Tastatur (Platz 11). Mit text=1 auf der Kommandozeile nichts davon: dann
        // bleibt die Shell eine reine Text-Shell (so prüfen manche Tests den Bildschirm Zeile für Zeile).
        char textopt[8];
        bool text_only = boot_cmdline_get("text", textopt, sizeof textopt) && strcmp(textopt, "1") == 0;
        if (kobj_screen() != NULL && !text_only) {
            cap_grant(&t->vm->caps, 9, kobj_screen(), CAP_R_ALL);
            cap_grant(&t->vm->caps, 11, kobj_keyboard(), CAP_R_READ | CAP_R_WRITE | CAP_R_TRANSFER);
            if (kobj_mouse() != NULL) {
                cap_grant(&t->vm->caps, 10, kobj_mouse(), CAP_R_READ | CAP_R_TRANSFER);
            }
        }
        ckpt_world_begin(id);       // die Welt der Shell: ab jetzt wird gesichert
    }
    if (extra != NULL) {
        cap_grant(&t->vm->caps, 3, extra, extra_rights);
    }
    if (bank) {
        cap_grant(&t->vm->caps, 4, kobj_bank_root(), CAP_R_READ | CAP_R_WRITE);   // Etappe 17: Vorführung (wie run … +bank)
    }
    return run_world(id);
}

/* Den Scheduler laufen lassen, bis der Start-Task id und alle übrigen fertig sind. */
static enum task_state run_world(int id) {
    sched_run(id);
    // Etappe 20b: die Welt ist zu Ende — ihr Haupt- und Protokoll-Terminal auch (Eingaben gehen wieder
    // an die Text-Konsole, die nächste Shell beginnt dort)
    term_set_main(NULL);
    term_set_log(NULL);
    // Wie ist er geendet? (Der Platz selbst ist danach schon frei — im Verlauf steht es.)
    for (size_t i = task_history_count(); i-- > 0;) {
        if (task_history(i)->id == id) {
            return task_history(i)->state;
        }
    }
    return TASK_DONE;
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

    // Etappe 10: Bildschirm über ein Schattenbild im RAM (braucht den Heap)
    trace_phase(PH_OUTPUT);
    if (console_use_shadow()) {
        TRACE(TC_BOOT, "Konsole zeichnet jetzt in ein Schattenbild (%lu KiB im Heap)",
              console_stats()->shadow_bytes / 1024);
    }
    TRACE(TC_BOOT, "Ausgabe-Ring: %lu Byte bisher, höchster Füllstand %lu", kprintf_stats()->bytes,
          (uint64_t)kprintf_stats()->max_used);
    explain_step(PH_OUTPUT);

    trace_phase(PH_SELFTEST);
    kprintf(ANSI_BOLD "Speicher" ANSI_RESET "\n");
    print_memory_status(reclaimed);
    mm_selftest();
    TRACE(TC_TEST, "Speicher-Selbsttest bestanden");
    explain_step(PH_SELFTEST);

    // --- Etappe 4: Hardware finden, Interrupts, Zeit, Eingabe ---------------
    trace_phase(PH_ACPI);
    acpi_init();
    explain_step(PH_ACPI);

    trace_phase(PH_APIC);
    apic_init();
    explain_step(PH_APIC);

    trace_phase(PH_TIMER);
    timer_init();
    irq_enable();       // ab hier unterbrechen Interrupts den Kernel — alles davor lief "am Stück"
    TRACE(TC_INT, "Interrupts eingeschaltet (sti)");
    explain_step(PH_TIMER);

    trace_phase(PH_KEYBOARD);
    keyboard_init();
    explain_step(PH_KEYBOARD);

    // --- Etappe 14: Geräte am PCI-Bus, virtio-blk -------------------------------
    trace_phase(PH_PCI);
    pci_init();
    blk_init();
    net_init();             // Etappe 19: die Netzkarte (virtio-net)
    gfx_init();             // Etappe 20: der Bildschirm als Capability (gibt es einen Framebuffer?)
    mouse_init();           // Etappe 20: der Zeiger (virtio-tablet)
    disk_init();
    ckpt_layout();          // Etappe 15: Platte aufteilen — Programme, Sicherung A, Sicherung B
    explain_step(PH_PCI);

    const struct acpi_info *ai = acpi_info();
    kprintf("\n" ANSI_BOLD "Interrupts und Zeit" ANSI_RESET "\n");
    kprintf("  ACPI         Revision %u, %d Tabellen, %d CPU(s), %d I/O APIC(s)\n", ai->revision, ai->ntables,
            ai->ncpus, ai->nioapics);
    kprintf("  APIC         Local APIC ID %u, alter PIC stummgeschaltet\n", apic_state()->lapic_id);
    kprintf("  Timer        TSC %lu MHz, %d Interrupts pro Sekunde\n", timer_tsc_hz() / 1000000, TIMER_HZ);
    kprintf("  Tastatur     %s\n", keyboard_ready() ? "PS/2, deutsches Layout" : "keine");
    print_devices();

    // --- Etappe 5: Programme in der VM ---------------------------------------
    trace_phase(PH_VM);
    kprintf("\n");
    vmboot_run_all();
    explain_step(PH_VM);

    // --- Etappe 6: Capabilities (die Programme oben haben sie schon benutzt) ---
    trace_phase(PH_CAPS);
    TRACE(TC_VM, "Kernel-Objekte: Konsole (%lu Verweise), Uhr (%lu Verweise)",
          (uint64_t)kobj_console()->refs, (uint64_t)kobj_clock()->refs);
    explain_step(PH_CAPS);

    // --- Etappe 7: Tasks ohne fork, Scheduler ---------------------------------
    trace_phase(PH_TASKS);
    kprintf("\n" ANSI_BOLD "Tasks" ANSI_RESET " (Scheduler, präemptiv über den Timer)\n");
    bank_init();            // Etappe 17: die Wurzel-Bank — so viel Speicher bekommen alle Tasks zusammen
    task_init();
    run_first_task("tasks", CAP_R_WRITE | CAP_R_TRANSFER, false, NULL, 0, false);
    explain_step(PH_TASKS);

    // --- Etappe 8: Nachrichten zwischen Tasks ----------------------------------
    trace_phase(PH_CHANNELS);
    kprintf("\n" ANSI_BOLD "Kanäle" ANSI_RESET " (Nachrichten mit Text und Handles)\n");
    run_first_task("kanal", CAP_R_WRITE | CAP_R_TRANSFER, false, NULL, 0, false);
    explain_step(PH_CHANNELS);

    // --- Etappe 13: Widerruf ----------------------------------------------------
    trace_phase(PH_REVOKE);
    kprintf("\n" ANSI_BOLD "Widerruf" ANSI_RESET " (Handles verleihen und zurücknehmen)\n");
    run_first_task("widerruf", CAP_R_WRITE | CAP_R_TRANSFER, false, NULL, 0, false);
    explain_step(PH_REVOKE);

    // --- Etappe 16: Handle-Listen -----------------------------------------------
    trace_phase(PH_HLIST);
    kprintf("\n" ANSI_BOLD "Handle-Listen" ANSI_RESET " (Handles aufbewahren — mehr, als die eigene Tabelle fasst)\n");
    run_first_task("bund", CAP_R_WRITE | CAP_R_TRANSFER, false, NULL, 0, false);
    explain_step(PH_HLIST);

    // --- Etappe 17: Speicherbänke ---------------------------------------------------
    trace_phase(PH_BANK);
    kprintf("\n" ANSI_BOLD "Speicherbänke" ANSI_RESET " (wer anlegt, bezahlt — zerstört man die Bank, endet alles daraus)\n");
    run_first_task("speicher", CAP_R_WRITE | CAP_R_TRANSFER, false, NULL, 0, true);
    explain_step(PH_BANK);

    // --- Etappe 18: Marken und die Ablage ---------------------------------------------
    trace_phase(PH_ABLAGE);
    kprintf("\n" ANSI_BOLD "Ablage" ANSI_RESET " (Schubladen statt Dateien — eine Marke sagt dem Dienst, welche)\n");
    run_first_task("schubladen", CAP_R_WRITE | CAP_R_TRANSFER, false, NULL, 0, false);
    explain_step(PH_ABLAGE);

    // --- Etappe 14: die Platte als Capability --------------------------------------
    trace_phase(PH_DISK);
    kprintf("\n" ANSI_BOLD "Platte" ANSI_RESET " (ein Handle, Ausschnitte davon, Rechte)\n");
    if (kobj_disk(0) != NULL) {
        run_first_task("platte", CAP_R_WRITE | CAP_R_TRANSFER, false, kobj_disk_demo(), disk_rights(), false);
    } else {
        kprintf("  keine Platte — Vorführung übersprungen (QEMU: -drive ... -device virtio-blk-pci)\n");
    }
    explain_step(PH_DISK);

    // --- Etappe 19: die Netzkarte als Capability ------------------------------------
    trace_phase(PH_NET);
    kprintf("\n" ANSI_BOLD "Netzkarte" ANSI_RESET " (der Kernel bewegt nur Rahmen — ARP, IP, UDP sind ein Programm)\n");
    if (kobj_nic() != NULL) {
        run_first_task("netzkarte", CAP_R_WRITE | CAP_R_TRANSFER, false, kobj_nic(), CAP_R_ALL, false);
    } else {
        kprintf("  keine Netzkarte — Vorführung übersprungen (QEMU: -netdev user,id=n -device virtio-net-pci,netdev=n)\n");
    }
    explain_step(PH_NET);

    // --- Etappe 20: Leinwände und der Bildschirm ------------------------------------
    trace_phase(PH_GFX);
    kprintf("\n" ANSI_BOLD "Grafik" ANSI_RESET " (Leinwände, und der Bildschirm als Capability)\n");
    if (kobj_screen() != NULL) {
        run_first_task("leinwand", CAP_R_WRITE | CAP_R_TRANSFER, false, kobj_screen(), CAP_R_ALL, false);
    } else {
        kprintf("  kein Bildschirm (Framebuffer) — Vorführung übersprungen\n");
    }
    explain_step(PH_GFX);

    // --- Etappe 15: Persistenz — gibt es eine Sicherung der Welt? ---------------------
    trace_phase(PH_PERSIST);
    ckpt_scan();
    explain_step(PH_PERSIST);

    trace_phase(PH_SHELL);
    explain_step(PH_SHELL);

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

    // run=NAME: ein Programm interaktiv starten (z. B. run=echo)
    if (boot_cmdline_get("run", opt, sizeof opt)) {
        vmboot_run_interactive(opt);
    }
    kprintf("\n" ANSI_GREEN "Etappe 9 ok." ANSI_RESET " Alle Etappen laufen.\n");

    // --- Etappe 9: die Shell — ab hier gehört der Rechner ihr ----------------
    // Bricht die Shell doch einmal ab (seit Etappe 11 liefern open/spawn bei Fehlern ein leeres
    // Handle, das sollte also nicht mehr vorkommen), startet der Kernel sie neu — als Sicherheitsnetz.
    // Nur "ende" beendet sie wirklich.
    enum task_state how = TASK_FREE;
    // Etappe 15: gibt es eine Sicherung, geht die alte Welt weiter — Shell, Jobs, Kanäle, alles
    int first = 0;
    if (ckpt_restore(&first)) {
        const struct ckpt_stats *cs = ckpt_stats();
        kprintf(ANSI_GREEN "Welt aus Sicherung Nr. %lu wiederhergestellt" ANSI_RESET " — %u Task(s) laufen weiter, "
                "wo sie waren.\n" ANSI_GRAY "(Die Shell wartet vielleicht schon auf eine Eingabe: Enter zeigt "
                "den Prompt.)" ANSI_RESET "\n", cs->restored_generation, cs->restored_tasks);
        how = run_world(first);
        if (how == TASK_DONE) {
            kprintf(ANSI_GRAY "(Shell beendet — zurück zur einfachen Eingabe)" ANSI_RESET "\n");
            echo_loop();
        }
        kprintf(ANSI_YELLOW "(die geladene Shell ist abgebrochen — starte eine frische)" ANSI_RESET "\n");
    }
    for (int tries = 0; tries < 10; tries++) {
        how = run_first_task("shell", CAP_R_READ | CAP_R_WRITE | CAP_R_TRANSFER, true, NULL, 0, false);
        if (how == TASK_DONE || how == TASK_FREE) {
            break;
        }
        kprintf(ANSI_YELLOW "(Shell abgebrochen%s)" ANSI_RESET "\n", tries < 9 ? " — starte sie neu" : "");
    }
    kprintf(ANSI_GRAY "(Shell %s — zurück zur einfachen Eingabe)" ANSI_RESET "\n",
            how == TASK_DONE ? "beendet" : "zu oft abgebrochen");
    echo_loop();
}
