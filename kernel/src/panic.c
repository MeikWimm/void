#include <stdarg.h>
#include <stdint.h>
#include "panic.h"
#include "console.h"
#include "io.h"
#include "kprintf.h"
#include "serial.h"
#include "trace.h"
#include "explain.h"

/* Vom Linker-Skript bzw. entry.S definiert. */
extern const char text_start[], text_end[];
extern char kernel_stack_bottom[], kernel_stack_top[];

/* --- Bekannte Stacks ------------------------------------------------------- */

/*
 * Der Stack-Walker liest nur aus Speicher, von dem wir *wissen*, dass er ein
 * Stack ist. Ein kaputter rbp, der zufällig wie eine Kerneladresse aussieht,
 * würde sonst einen zweiten Fehler mitten in der Fehlerausgabe auslösen.
 */
#define MAX_STACKS 32
static struct { uintptr_t lo, hi; } stacks[MAX_STACKS];
static int nstacks;

void stack_register(void *lo, void *hi) {
    if (nstacks < MAX_STACKS) {
        stacks[nstacks].lo = (uintptr_t)lo;
        stacks[nstacks].hi = (uintptr_t)hi;
        nstacks++;
    }
}

/*
 * In welchem bekannten Stack liegen [addr, addr + len) vollständig?
 * 0 = Kernel-Stack, 1.. = registrierte Stacks (IST), -1 = in keinem.
 */
static int stack_of(uintptr_t addr, size_t len) {
    if (addr & 7) {
        return -1;
    }
    if (addr >= (uintptr_t)kernel_stack_bottom && addr + len <= (uintptr_t)kernel_stack_top) {
        return 0;
    }
    for (int i = 0; i < nstacks; i++) {
        if (addr >= stacks[i].lo && addr + len <= stacks[i].hi) {
            return i + 1;
        }
    }
    return -1;
}

static bool on_stack(uintptr_t addr, size_t len) {
    return stack_of(addr, len) >= 0;
}

static bool in_text(uint64_t addr) {
    return addr >= (uintptr_t)text_start && addr < (uintptr_t)text_end;
}

/* --- Stack-Trace ----------------------------------------------------------- */

/*
 * Stack-Trace über Frame-Pointer.
 *
 * Weil wir mit -fno-omit-frame-pointer kompilieren, beginnt jede Funktion mit
 *     push %rbp ; mov %rsp, %rbp
 * Dadurch zeigt rbp immer auf ein kleines "Frame":
 *     [rbp + 0]  rbp der aufrufenden Funktion   -> nächstes Frame
 *     [rbp + 8]  Rücksprungadresse               -> wo der Aufrufer weitermacht
 * Das ergibt eine verkettete Liste durch den Stack. _start (entry.S) setzt
 * rbp = 0, also endet die Kette dort.
 */
struct frame {
    struct frame *next;
    uint64_t      ret;
};

/*
 * has_rip = false: Trace aus panic() — nur die rbp-Kette.
 * has_rip = true:  Trace aus einer Exception — zuerst der fehlerhafte Befehl
 *                  (rip darf dabei auch 0 sein: Aufruf über NULL-Funktionszeiger!),
 *                  dann ein vermuteter Aufrufer von [rsp], dann die rbp-Kette.
 */
static void walk(bool has_rip, uint64_t rip, uint64_t rbp, uint64_t rsp) {
    kprintf(ANSI_GRAY "Stack-Trace (addr2line -f -i -e build/void.elf <adresse>):\n");
    int depth = 0;
    struct frame *f = (struct frame *)rbp;

    if (has_rip) {
        kprintf("  #%-2d %p\n", depth++, (void *)rip);

        /*
         * Ist die Exception passiert, bevor die Funktion ihren Frame angelegt hat
         * (ganz am Anfang, oder in Funktionen ganz ohne Frame), dann gehört rbp
         * noch dem Aufrufer, und der Aufrufer selbst fehlt in der Kette. Seine
         * Rücksprungadresse liegt dann aber genau oben auf dem Stack. Ob das so
         * ist, wissen wir nicht sicher — deshalb mit "?" markiert (wie Linux).
         */
        if (on_stack(rsp, 16)) {
            uint64_t top = *(uint64_t *)rsp;
            if (top == rbp) {
                // "push rbp" schon gelaufen, "mov rbp, rsp" noch nicht:
                // die Rücksprungadresse liegt einen Eintrag tiefer.
                top = *(uint64_t *)(rsp + 8);
            }
            uint64_t chain_ret = on_stack(rbp, sizeof(struct frame)) ? f->ret : 0;
            if (in_text(top) && top != chain_ret) {
                kprintf("  ?   %p\n", (void *)(top - 1));
            }
        }
    }

    // Gleiche Rücksprungadressen hintereinander (Rekursion) werden zusammengefasst.
    uint64_t last = 0;
    int repeats = 0, printed = 0;
    for (int steps = 0; f != NULL && steps < 4096; steps++, depth++) {
        if (!on_stack((uintptr_t)f, sizeof(struct frame))) {
            kprintf("  <Frame-Pointer %p liegt in keinem bekannten Stack>\n", (void *)f);
            break;
        }
        if (!in_text(f->ret)) {
            break;
        }
        // ret zeigt auf den Befehl *nach* dem call. Bei noreturn-Funktionen wie
        // panic() gehört der oft schon zu einer anderen Zeile — ret - 1 liegt
        // garantiert noch im call-Befehl, addr2line findet so die Aufrufstelle.
        uint64_t site = f->ret - 1;
        if (site == last) {
            repeats++;
        } else {
            if (repeats > 0) {
                kprintf("  ... %d weitere Male dieselbe Adresse (Rekursion?)\n", repeats);
                repeats = 0;
            }
            if (printed++ >= 24) {
                kprintf("  ... (gekürzt)\n");
                break;
            }
            kprintf("  #%-2d %p\n", depth, (void *)site);
            last = site;
        }
        // Stack wächst nach unten: auf *demselben* Stack muss der Aufrufer höher
        // liegen. Wechselt die Kette den Stack (Handler auf IST-Stack -> unterbrochener
        // Code auf dem Kernel-Stack), gilt diese Regel nicht.
        if (f->next != NULL && f->next <= f &&
            stack_of((uintptr_t)f->next, sizeof(struct frame)) ==
            stack_of((uintptr_t)f, sizeof(struct frame))) {
            break;
        }
        f = f->next;
    }
    if (repeats > 0) {
        kprintf("  ... %d weitere Male dieselbe Adresse (Rekursion?)\n", repeats);
    }
    kprintf(ANSI_RESET);
}

void stack_trace_from(uint64_t rbp) {
    walk(false, 0, rbp, 0);
}

void stack_trace_fault(uint64_t rip, uint64_t rbp, uint64_t rsp) {
    walk(true, rip, rbp, rsp);
}

/* --- Panic ----------------------------------------------------------------- */

static volatile enum { RUNNING, PANICKING, PANIC_NESTED, HALTED } panic_state = RUNNING;

bool panic_enter(const char *what, uint64_t where) {
    __asm__ volatile ("cli");   // ab hier stört uns kein Interrupt mehr

    switch (panic_state) {
    case RUNNING:
        panic_state = PANICKING;
        // Ab hier am Ausgabe-Ring vorbei: jede Zeile soll sofort erscheinen. Was noch im
        // Ring wartete, kommt vorher heraus (es ist älter als die Panic). Davor und danach
        // den Parser zurücksetzen: der Fehler kann mitten in einer Escape-Sequenz passiert
        // sein — sonst läse die Konsole den Ring-Rest bzw. die Meldung als Befehl.
        console_suspend(false);    // Etappe 20: gehörte der Bildschirm dem Desktop — die Panic muss man sehen
        console_reset_parser();
        kprintf_panic_mode();
        console_reset_parser();
        return true;

    case PANICKING:
        /*
         * Fehler *während* der Fehlerausgabe. Häufigste Ursache: die Ausgabe
         * selbst (z. B. Framebuffer nicht gemappt). Also Bildschirm abschalten
         * und nur noch seriell melden — ein drittes Mal versuchen wir es nicht.
         */
        panic_state = PANIC_NESTED;
        console_disable();      // ab hier geht kprintf nur noch auf die serielle Schnittstelle
        kprintf("\n(Fehler während der Panic-Ausgabe: %s bei %p — Bildschirm abgeschaltet, angehalten)\n",
                what, (void *)where);
        return false;

    case PANIC_NESTED:
    case HALTED:
        // Nochmal verschachtelt, oder ein NMI hat das angehaltene System geweckt:
        // still bleiben.
        return false;
    }
    return false;
}

void panic_halt(void) {
    // Trace für den Viewer mitschicken — er zeigt dann, was bis zum Absturz passiert ist.
    // Geht dabei etwas schief, greift die Zustandsmaschine oben (PANIC_NESTED).
    explain_export(true);
    panic_state = HALTED;
    halt_forever();
}

void panic_at(const char *file, int line, const char *fmt, ...) {
    TRACE(TC_ERR, "panic() aufgerufen von %#lx (Zeile %lu)",
          (uint64_t)__builtin_return_address(0), (uint64_t)line);
    // Rücksprungadresse - 1: panic ist noreturn, die Adresse selbst kann schon hinter dem Aufrufer liegen.
    if (!panic_enter("panic()", (uint64_t)__builtin_return_address(0) - 1)) {
        halt_forever();
    }

    kprintf("\n" ANSI_BOLD "\x1b[41m" " KERNEL PANIC " ANSI_RESET " " ANSI_RED);
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
    kprintf(ANSI_RESET "\n" ANSI_GRAY "  bei %s:%d" ANSI_RESET "\n", file, line);

    stack_trace_from((uint64_t)__builtin_frame_address(0));
    panic_halt();
}
