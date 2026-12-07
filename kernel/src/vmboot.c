#include "vmboot.h"
#include "task.h"
#include "console.h"
#include "initrd.h"
#include "kprintf.h"
#include "kstring.h"
#include "timer.h"
#include "trace.h"

#define BUDGET 5000000      // Anweisungen pro Programm beim Start (fib braucht ~0,65 Mio.)

static struct vmboot_result results[VMBOOT_MAX];
static size_t nresults;

static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

/* Ein Programm laufen lassen; Ergebnis in r. Gibt die Konsole und die Uhr als Handles mit. */
static void run(struct vm_module *m, struct vmboot_result *r, uint64_t budget, uint32_t console_rights) {
    struct vm_task *t = vm_task_new(m);
    if (t == NULL) {
        ksnprintf(r->error, sizeof r->error, "kein Speicher für den Lauf");
        return;
    }
    // Kein fork: der Erzeuger (hier der Kernel) legt fest, was das Programm bekommt.
    cap_grant(&t->caps, 0, kobj_console(), console_rights);
    cap_grant(&t->caps, 1, kobj_clock(), CAP_R_READ);
    // Etappe 21: der Katalog zum Lesen (nicht weitergeben) — die Tests zu Katalog.build brauchen ihn
    cap_grant(&t->caps, 2, kobj_catalog(), CAP_R_READ);
    uint64_t t0 = timer_now_us();
    // vm_run gibt beim Timer-Tick ab (Etappe 7) — hier ohne Scheduler einfach weitermachen
    while (t->executed < budget) {
        enum vm_status st = vm_run(t, budget - t->executed);
        if (st == VM_BLOCKED && t->block == BLOCK_TIME) {
            while (timer_now_us() < t->block_until) {
                kprintf_flush();
                __asm__ volatile ("hlt");       // sleep(): bis zum Zeitpunkt schlafen
            }
        } else if (st == VM_BLOCKED && t->block == BLOCK_KEY && budget == UINT64_MAX) {
            kprintf_flush();
            __asm__ volatile ("hlt");           // interaktiv: auf eine Taste warten
        } else if (st != VM_RUNNING) {
            break;
        }
    }
    if (t->status == VM_RUNNING) {
        t->status = VM_TRAP;
        t->trap = "Zeitbudget aufgebraucht (Endlosschleife?)";
    } else if (t->status == VM_BLOCKED) {
        t->status = VM_TRAP;
        t->trap = "wartet auf etwas, das es beim Start nicht gibt";
    }
    r->us = timer_now_us() - t0;
    r->ran = true;
    r->status = t->status;
    r->exit_code = t->exit_code;
    r->executed = t->executed;
    if (t->status == VM_TRAP) {
        ksnprintf(r->error, sizeof r->error, "%s", t->trap);
        ksnprintf(r->where, sizeof r->where, "%s, Byte %u",
                  t->trap_func < m->nfuncs ? m->funcs[t->trap_func].name : "?", t->trap_pc);
    }
    vm_task_free(t);
}

void vmboot_run_all(void) {
    if (!initrd_init()) {
        kprintf(ANSI_YELLOW "  Programme    keine (programs.tar fehlt)" ANSI_RESET "\n");
        return;
    }
    kprintf(ANSI_BOLD "Programme" ANSI_RESET " (programs.tar, %lu Dateien)\n", (uint64_t)initrd_count());

    for (size_t i = 0; i < initrd_count() && nresults < VMBOOT_MAX; i++) {
        const struct initrd_file *f = initrd_get(i);
        if (!ends_with(f->name, ".vbc")) {
            continue;
        }
        struct vmboot_result *r = &results[nresults++];
        ksnprintf(r->name, sizeof r->name, "%s", f->name);
        struct vm_module *m = vm_load(f->name, f->data, f->size, r->error, sizeof r->error);
        if (m == NULL) {
            kprintf("  %-22s " ANSI_RED "abgelehnt" ANSI_RESET "  %s\n", f->name, r->error);
            continue;
        }
        r->verified = true;
        r->nfuncs = m->nfuncs;
        r->ninstr = m->ninstr;
        r->mem_size = m->mem_size;

        // Beim Start laufen nur die Vorführprogramme (Konsole zum Schreiben + Uhr) und die Tests.
        // Die anderen brauchen mehr Handles (Katalog, Kanäle) oder warten auf Eingaben —
        // sie starten später über den Scheduler (Etappe 7) bzw. die Shell (Etappe 9).
        static const char *const at_boot[] = { "hello.vbc", "fib.vbc", "caps.vbc", "primzahlen.vbc", "sprache.vbc" };
        bool run_now = strchr_count(f->name, '/') != 0;     // tests/...
        for (size_t k = 0; k < sizeof at_boot / sizeof at_boot[0]; k++) {
            run_now |= strcmp(f->name, at_boot[k]) == 0;
        }
        if (!run_now) {
            kprintf("  %-22s " ANSI_GREEN "geprüft" ANSI_RESET "    %u Funktionen, %u Anweisungen (startet später)\n",
                    f->name, m->nfuncs, m->ninstr);
            vm_module_free(m);
            continue;
        }
        kprintf("  %-22s " ANSI_GREEN "geprüft" ANSI_RESET "    %u Funktionen, %u Anweisungen — läuft:\n",
                f->name, m->nfuncs, m->ninstr);
        kprintf(ANSI_CYAN);
        run(m, r, BUDGET, CAP_R_WRITE);    // beim Start: nur schreiben, sonst könnte getc den Boot anhalten
        kprintf(ANSI_RESET);
        if (r->status == VM_DONE) {
            kprintf("  %-22s " ANSI_GREEN "beendet" ANSI_RESET "    Exit-Code %ld, %lu Anweisungen in %lu µs\n",
                    "", r->exit_code, r->executed, r->us);
        } else {
            kprintf("  %-22s " ANSI_YELLOW "abgebrochen" ANSI_RESET " %s (%s) — der Kernel läuft weiter\n",
                    "", r->error, r->where);
        }
        vm_module_free(m);
    }
}

size_t vmboot_count(void) {
    return nresults;
}

const struct vmboot_result *vmboot_get(size_t i) {
    return i < nresults ? &results[i] : NULL;
}

bool vmboot_run_interactive(const char *name) {
    char file[64];
    ksnprintf(file, sizeof file, "%s.vbc", name);
    const struct initrd_file *f = initrd_find(file);
    if (f == NULL) {
        kprintf(ANSI_YELLOW "Programm %s nicht gefunden" ANSI_RESET "\n", file);
        return false;
    }
    char err[128];
    struct vm_module *m = vm_load(f->name, f->data, f->size, err, sizeof err);
    if (m == NULL) {
        kprintf(ANSI_RED "%s abgelehnt: %s" ANSI_RESET "\n", file, err);
        return false;
    }
    struct vmboot_result r = { 0 };
    kprintf("\n" ANSI_GRAY "--- %s startet (Handles: 0 = Konsole, 1 = Uhr) ---" ANSI_RESET "\n", file);
    run(m, &r, UINT64_MAX, CAP_R_READ | CAP_R_WRITE | CAP_R_TRANSFER);
    if (r.status == VM_DONE) {
        kprintf(ANSI_GRAY "--- %s beendet, Exit-Code %ld, %lu Anweisungen ---" ANSI_RESET "\n", file,
                r.exit_code, r.executed);
    } else {
        kprintf(ANSI_YELLOW "--- %s abgebrochen: %s (%s) ---" ANSI_RESET "\n", file, r.error, r.where);
    }
    vm_module_free(m);
    return true;
}

struct vm_task *vmboot_trace_hello(void) {
    const struct initrd_file *f = initrd_find("hello.vbc");
    if (f == NULL) {
        return NULL;
    }
    char err[128];
    struct vm_module *m = vm_load(f->name, f->data, f->size, err, sizeof err);
    if (m == NULL) {
        return NULL;
    }
    struct vm_task *t = vm_task_new(m);
    if (t == NULL) {
        vm_module_free(m);
        return NULL;
    }
    cap_grant(&t->caps, 0, kobj_console(), CAP_R_WRITE);
    cap_grant(&t->caps, 1, kobj_clock(), CAP_R_READ);
    t->logging = true;
    return t;   // Aufrufer startet, zeigt den Mitschnitt und gibt alles frei
}
