#include <stdarg.h>
#include <stdint.h>
#include "panic.h"
#include "console.h"
#include "io.h"
#include "kprintf.h"

/* Vom Linker-Skript definiert: Anfang und Ende des Kernel-Codes. */
extern const char text_start[], text_end[];

/*
 * Stack-Trace über Frame-Pointer.
 *
 * Weil wir mit -fno-omit-frame-pointer kompilieren, beginnt jede Funktion mit
 *     push %rbp ; mov %rsp, %rbp
 * Dadurch zeigt rbp immer auf ein kleines "Frame":
 *     [rbp + 0]  rbp der aufrufenden Funktion   -> nächstes Frame
 *     [rbp + 8]  Rücksprungadresse               -> wo der Aufrufer weitermacht
 * Das ergibt eine verkettete Liste durch den Stack. Limine startet uns mit
 * rbp = 0, also endet die Kette dort.
 */
struct frame {
    struct frame *next;
    uint64_t      ret;
};

static void stack_trace(void) {
    kprintf(ANSI_GRAY "Stack-Trace (addr2line -f -e build/void.elf <adresse>):\n");
    struct frame *f = __builtin_frame_address(0);
    for (int depth = 0; f != NULL && depth < 16; depth++) {
        // Plausibilitätsprüfung: ein kaputter rbp darf uns nicht in den Abgrund reißen.
        if (((uintptr_t)f & 7) != 0 || (uintptr_t)f < 0xffff800000000000ULL) {
            kprintf("  <ungültiger Frame-Pointer %p>\n", (void *)f);
            break;
        }
        if (f->ret < (uintptr_t)text_start || f->ret >= (uintptr_t)text_end) {
            break;
        }
        // ret zeigt auf den Befehl *nach* dem call. Bei noreturn-Funktionen wie
        // panic() gehört der oft schon zu einer anderen Zeile — ret - 1 liegt
        // garantiert noch im call-Befehl, addr2line findet so die Aufrufstelle.
        kprintf("  #%-2d %p\n", depth, (void *)(f->ret - 1));
        if (f->next != NULL && f->next <= f) {
            break;  // Stack wächst nach unten: der Aufrufer muss höher liegen
        }
        f = f->next;
    }
    kprintf(ANSI_RESET);
}

void panic_at(const char *file, int line, const char *fmt, ...) {
    __asm__ volatile ("cli");   // ab hier stört uns kein Interrupt mehr

    kprintf("\n" ANSI_BOLD "\x1b[41m" " KERNEL PANIC " ANSI_RESET " " ANSI_RED);
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
    kprintf(ANSI_RESET "\n" ANSI_GRAY "  bei %s:%d" ANSI_RESET "\n", file, line);

    stack_trace();
    halt_forever();
}
