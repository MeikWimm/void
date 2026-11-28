#include <stdint.h>
#include "selftest.h"
#include "console.h"
#include "idt.h"
#include "kprintf.h"
#include "kstring.h"
#include "panic.h"

/*
 * noinline, damit im Stack-Trace mehrere Ebenen sichtbar sind
 * (sonst würde der Compiler alles in selftest_run hineinziehen).
 */

__attribute__((noinline)) static void test_panic(void) {
    panic("Test-Panic: %d + %d ist nicht %d", 2, 2, 5);
}

__attribute__((noinline)) static int divide(int a, int b) {
    return a / b;
}

__attribute__((noinline)) static void test_div0(void) {
    // Beide Werte volatile: GCC soll nichts über sie wissen. Mit einer festen 1
    // würde er "1 / x" ohne Divisionsbefehl ausrechnen (Ergebnis ist nur für
    // x = ±1 nicht 0) — und weil Teilen durch 0 in C undefiniert ist, darf er
    // dabei einfach 0 liefern. Die CPU sähe dann nie einen div-Befehl.
    volatile int a = 42, zero = 0;
    kprintf("42 / 0 = %d\n", divide(a, zero));
}

__attribute__((noinline)) static void test_null(void) {
    volatile uint64_t *p = NULL;
    kprintf("*NULL = %lu\n", *p);
}

__attribute__((noinline)) static void test_gpf(void) {
    // x86_64 nutzt nur 48 Adressbits; die oberen 16 müssen Kopien von Bit 47 sein
    // ("kanonisch"). Diese Adresse ist es nicht -> General Protection Fault.
    volatile uint64_t *p = (volatile uint64_t *)0x8000000000000000ULL;
    *p = 1;
}

__attribute__((noinline)) static void test_ud(void) {
    __asm__ volatile ("ud2");   // garantiert ungültiger Befehl
}

__attribute__((noinline)) static void test_int3(void) {
    __asm__ volatile ("int3");
    kprintf("... und nach dem Breakpoint läuft der Kernel normal weiter.\n");
}

/*
 * Endlose Rekursion: jeder Aufruf belegt ~600 Byte Stack. Nach ~100 Aufrufen
 * ist der 64-KiB-Kernel-Stack voll, der nächste Schreibzugriff trifft die
 * schreibgeschützte .rodata-Seite darunter -> Page Fault. Die CPU will das
 * Exception-Frame auf denselben (vollen) Stack legen -> zweiter Fehler beim
 * Ausliefern des ersten = Double Fault. Der läuft auf dem eigenen IST-Stack
 * und kann deshalb noch eine Meldung ausgeben.
 */
__attribute__((noinline)) static uint64_t recurse(uint64_t depth) {
    volatile uint8_t buf[512];
    buf[0] = (uint8_t)depth;
    if (depth == UINT64_MAX) {      // nie wahr — verhindert nur die Warnung "endlose Rekursion"
        return 0;
    }
    return recurse(depth + 1) + buf[0];   // "+ buf[0]" danach: kein Tail Call möglich
}

__attribute__((noinline)) static void test_stack(void) {
    kprintf("Tiefe: %lu\n", recurse(0));
}

__attribute__((noinline)) static void test_nullcall(void) {
    void (*volatile fn)(void) = NULL;   // volatile: GCC soll den Aufruf nicht "wissen"
    fn();
}

/* Panic innerhalb eines Interrupt-Handlers: der Trace muss durch den Interrupt hindurch reichen. */
__attribute__((noinline)) static void panicking_handler(struct interrupt_frame *f) {
    panic("Panic im Handler für Vektor %lu", f->vector);
}

__attribute__((noinline)) static void test_intpanic(void) {
    idt_set_handler(0x40, panicking_handler);
    __asm__ volatile ("int $0x40");
}

/* Wie intpanic, aber Vektor 2 (NMI) läuft auf eigenem IST-Stack: der Trace muss den Stack wechseln. */
__attribute__((noinline)) static void test_istpanic(void) {
    idt_set_handler(2, panicking_handler);
    __asm__ volatile ("int $2");
}

static const struct {
    const char *name;
    void (*fn)(void);
    const char *what;
} tests[] = {
    { "panic", test_panic, "panic() aufrufen" },
    { "div0",  test_div0,  "durch 0 teilen" },
    { "null",  test_null,  "NULL-Zeiger lesen" },
    { "gpf",   test_gpf,   "nicht-kanonische Adresse schreiben" },
    { "ud",    test_ud,    "ungültigen Befehl ausführen" },
    { "int3",  test_int3,  "Breakpoint auslösen (behebbar)" },
    { "stack", test_stack, "Stack durch endlose Rekursion überlaufen lassen" },
    { "nullcall", test_nullcall, "Funktion über NULL-Zeiger aufrufen" },
    { "intpanic", test_intpanic, "panic() in einem Interrupt-Handler" },
    { "istpanic", test_istpanic, "panic() in einem Handler auf IST-Stack (Vektor 2)" },
};

void selftest_run(const char *name) {
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        if (strcmp(name, tests[i].name) == 0) {
            kprintf(ANSI_YELLOW "Selbsttest \"%s\": %s ..." ANSI_RESET "\n", name, tests[i].what);
            tests[i].fn();
            return;
        }
    }
    kprintf(ANSI_YELLOW "Unbekannter Selbsttest \"%s\"" ANSI_RESET "\n", name);
}
