#include <stdint.h>
#include "selftest.h"
#include "console.h"
#include "heap.h"
#include "idt.h"
#include "mm.h"
#include "pmm.h"
#include "vmm.h"
#include "kprintf.h"
#include "kstring.h"
#include "panic.h"
#include "timer.h"
#include "trace.h"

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
    idt_set_handler(0x50, panicking_handler);
    __asm__ volatile ("int $0x50");
}

/* Wie intpanic, aber Vektor 2 (NMI) läuft auf eigenem IST-Stack: der Trace muss den Stack wechseln. */
__attribute__((noinline)) static void test_istpanic(void) {
    idt_set_handler(2, panicking_handler);
    __asm__ volatile ("int $2");
}

/* --- Speicher-Fehler ------------------------------------------------------ */

__attribute__((noinline)) static void test_uaf(void) {
    volatile uint8_t *p = kmalloc(8000);
    p[0] = 1;
    kfree((void *)p);
    kprintf("kfree erledigt, jetzt noch einmal hineinschreiben ...\n");
    p[0] = 2;       // Seiten sind ungemappt -> Page Fault
}

__attribute__((noinline)) static void test_overflow(void) {
    volatile uint8_t *p = kmalloc(5000);
    kprintf("5000 Byte angefordert, schreibe 6000 ...\n");
    for (int i = 0; i < 6000; i++) {
        p[i] = (uint8_t)i;      // ab Byte 5008 beginnt die Guard-Seite
    }
}

__attribute__((noinline)) static void test_doublefree(void) {
    void *p = kmalloc(64);
    kfree(p);
    kfree(p);
}

__attribute__((noinline)) static void test_writeafterfree(void) {
    volatile uint8_t *p = kmalloc(64);
    kfree((void *)p);
    p[20] = 0x42;               // kleines Objekt: Seite bleibt gemappt, aber das Muster ist kaputt
    kprintf("Geschrieben, nächstes kmalloc(64) prüft das Muster ...\n");
    kmalloc(64);
}

__attribute__((noinline)) static void test_freelist(void) {
    uint64_t *p = kmalloc(64);
    kfree(p);
    p[0] = 0x1234;              // genau dort steht der Freilisten-Zeiger
    kprintf("Freilisten-Zeiger überschrieben, kmalloc(64) ...\n");
    kmalloc(64);
}

__attribute__((noinline)) static void test_pmmdoublefree(void) {
    uint64_t page = pmm_alloc();
    pmm_free(page);
    pmm_free(page);
}

/* Kein Absturz-Test: den ganzen Speicher mit kleinen Objekten füllen, alles freigeben — danach muss er wieder nutzbar sein. */
__attribute__((noinline)) static void test_exhaust(void) {
    uint64_t free_before = pmm_stats().free_pages;
    void *head = NULL;
    uint64_t n = 0;
    for (void *p; (p = kmalloc(1024)) != NULL; n++) {
        *(void **)p = head;     // die Objekte selbst bilden die Liste — kein Extra-Speicher nötig
        head = p;
    }
    kprintf("  %lu Objekte à 1024 Byte belegt, PMM frei: %lu Seiten\n", n, pmm_stats().free_pages);
    while (head != NULL) {
        void *next = *(void **)head;
        kfree(head);
        head = next;
    }
    struct heap_stats hs = heap_stats();
    kprintf("  alles freigegeben, PMM frei: %lu Seiten (vorher %lu), Slabs: %lu\n",
            pmm_stats().free_pages, free_before, hs.slabs);
    // Bis auf je einen Reserve-Slab pro Größenklasse muss alles zurück sein.
    kassert(pmm_stats().free_pages + 7 >= free_before);
    void *big = kmalloc(5000);
    kassert(big != NULL);
    kfree(big);
    kprintf(ANSI_GREEN "  Speicher nach Erschöpfung wieder voll nutzbar." ANSI_RESET "\n");
}

__attribute__((noinline)) static void test_badfree(void) {
    int local;
    kfree(&local);
}

/*
 * Lange Ausgaben dürfen den Timer nicht aufhalten. Vergleich: wie viele Timer-Interrupts
 * kamen, und wie viele hätten es laut TSC sein müssen? Fehlen welche, waren die
 * Interrupts zu lange gesperrt (mehr als 10 ms am Stück: dann geht ein Tick verloren).
 */
static void test_ticks(void) {
    // Ein Block aus 40 Zeilen à 150 Zeichen (6 KiB) pro kprintf: dauert sicher länger als ein Tick
    static char block[40 * 151 + 1];
    for (int l = 0; l < 40; l++) {
        for (int i = 0; i < 150; i++) {
            block[l * 151 + i] = (char)('a' + (l + i) % 26);
        }
        block[l * 151 + 150] = '\n';
    }
    uint64_t t0 = rdtsc(), k0 = timer_ticks();
    for (int i = 0; i < 15; i++) {
        kprintf("%s", block);
    }
    uint64_t t1 = rdtsc(), k1 = timer_ticks();
    uint64_t us = (t1 - t0) * 1000000 / timer_tsc_hz();
    uint64_t expected = us * TIMER_HZ / 1000000;
    uint64_t got = k1 - k0;
    int64_t lost = (int64_t)expected - (int64_t)got;
    kprintf("  Ausgabe-Test: %lu ms, %lu Timer-Interrupts, erwartet %lu -> verloren: %ld\n",
            us / 1000, got, expected, lost > 0 ? lost : 0);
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
    { "uaf",      test_uaf,      "großes Objekt nach kfree benutzen" },
    { "overflow", test_overflow, "über das Ende eines großen Objekts schreiben" },
    { "doublefree", test_doublefree, "kleines Objekt doppelt freigeben" },
    { "writeafterfree", test_writeafterfree, "kleines Objekt nach kfree beschreiben" },
    { "badfree",  test_badfree,  "Stack-Adresse an kfree geben" },
    { "freelist", test_freelist, "Freilisten-Zeiger eines freien Objekts überschreiben" },
    { "pmmdoublefree", test_pmmdoublefree, "physische Seite doppelt freigeben" },
    { "ticks",    test_ticks,    "lange Ausgaben: gehen dabei Timer-Interrupts verloren? (kein Absturz)" },
    { "exhaust",  test_exhaust,  "Speicher mit kleinen Objekten füllen und wieder freigeben (kein Absturz)" },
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

/* --- Selbsttest der Speicherverwaltung (bei jedem Start) ------------------ */

static uint32_t rng_state = 12345;
static uint32_t rng(void) {        // einfacher Pseudozufall (LCG), reicht für Tests
    rng_state = rng_state * 1103515245u + 12345u;
    return rng_state >> 8;
}

#define NPAGES 64
#define NALLOCS 250     // < 256: jedes Objekt bekommt ein eigenes Byte-Muster

static void pmm_test(void) {
    static uint64_t pages[NPAGES];
    uint64_t before = pmm_stats().free_pages;

    for (int i = 0; i < NPAGES; i++) {
        pages[i] = pmm_alloc();
        kassert(pages[i] != 0 && pages[i] % PAGE_SIZE == 0);
        for (int j = 0; j < i; j++) {
            kassert(pages[j] != pages[i]);              // nie dieselbe Seite zweimal
        }
        *(uint64_t *)phys_to_virt(pages[i]) = pages[i] ^ 0xA5A5A5A5A5A5A5A5ULL;
    }
    for (int i = 0; i < NPAGES; i++) {
        kassert(*(uint64_t *)phys_to_virt(pages[i]) == (pages[i] ^ 0xA5A5A5A5A5A5A5A5ULL));
        pmm_free(pages[i]);
    }
    uint64_t c = pmm_alloc_contig(16);
    kassert(c != 0);
    pmm_free_contig(c, 16);
    kassert(pmm_stats().free_pages == before);
}

static void heap_test(void) {
    static uint8_t *ptrs[NALLOCS];
    static uint32_t sizes[NALLOCS];
    struct heap_stats before = heap_stats();
    uint64_t free_before = pmm_stats().free_pages;
    uint64_t pt_before = vmm_pt_pages();

    // Unmögliche Größen: NULL statt Unsinn (die VM wird später Größen aus Programmen berechnen)
    kassert(kmalloc(SIZE_MAX) == NULL);
    kassert(kmalloc(SIZE_MAX - 20) == NULL);
    kassert(kmalloc(1ULL << 63) == NULL);
    kassert(kmalloc(1ULL << 40) == NULL);           // 1 TiB: mehr als RAM da ist

    // Viele große Zyklen: Heap-Adressen wandern immer weiter, aber leere
    // Seitentabellen müssen zurückkommen (sonst wächst der Verbrauch ohne Ende).
    uint64_t pt_cycle = vmm_pt_pages();
    for (int i = 0; i < 2000; i++) {
        void *p = kmalloc(5000);
        kassert(p != NULL);
        kfree(p);
    }
    kassert(vmm_pt_pages() <= pt_cycle + 3);
    kassert(pmm_stats().free_pages + (vmm_pt_pages() - pt_before) == free_before);

    // Größen an den Klassengrenzen
    static const size_t borders[] = { 0, 1, 15, 16, 17, 1023, 1024, 1025, 4080, 4096, 4097, 65536 };
    for (size_t i = 0; i < sizeof borders / sizeof borders[0]; i++) {
        uint8_t *p = kmalloc(borders[i]);
        kassert(p != NULL && ((uint64_t)p & 15) == 0);
        memset(p, 0x5A, borders[i]);
        kfree(p);
    }

    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < NALLOCS; i++) {
            if (ptrs[i] != NULL) {
                continue;
            }
            // überwiegend klein, ab und zu groß (bis 12 KiB)
            sizes[i] = (rng() % 8 == 0) ? 1025 + rng() % 11000 : 1 + rng() % 1024;
            ptrs[i] = kmalloc(sizes[i]);
            kassert(ptrs[i] != NULL);
            kassert(((uint64_t)ptrs[i] & 15) == 0);
            memset(ptrs[i], (uint8_t)i, sizes[i]);
        }
        // Prüfen, dass sich keine zwei Objekte überlappen: jedes hat noch sein Muster
        for (int i = 0; i < NALLOCS; i++) {
            for (uint32_t k = 0; k < sizes[i]; k++) {
                kassert(ptrs[i][k] == (uint8_t)i);
            }
        }
        // Jedes zweite freigeben; in Runde 2 alle
        for (int i = round == 0 ? 1 : 0; i < NALLOCS; i += round == 0 ? 2 : 1) {
            kfree(ptrs[i]);
            ptrs[i] = NULL;
        }
    }
    struct heap_stats after = heap_stats();
    kassert(after.small_objects == before.small_objects);
    kassert(after.large_objects == before.large_objects && after.large_pages == before.large_pages);
    // Bilanz auf die Seite genau: weg sind nur neue Slabs und neue Seitentabellen.
    uint64_t kept = (after.slabs - before.slabs) + (vmm_pt_pages() - pt_before);
    kassert(pmm_stats().free_pages + kept == free_before);
}

/* Hat `addr` genau die Rechte `want` (VMM_WRITE/VMM_EXEC)? */
static void expect_flags(const void *addr, unsigned want, const char *what) {
    uint64_t phys;
    unsigned flags;
    if (!vmm_query((uint64_t)addr, &phys, &flags)) {
        panic("Selbsttest: %s (%p) ist nicht gemappt", what, addr);
    }
    if (flags != want) {
        panic("Selbsttest: %s (%p) hat Rechte %s%s, erwartet %s%s", what, addr,
              (flags & VMM_WRITE) ? "W" : "-", (flags & VMM_EXEC) ? "X" : "-",
              (want & VMM_WRITE) ? "W" : "-", (want & VMM_EXEC) ? "X" : "-");
    }
}

static void vmm_test(void) {
    extern char text_start[], rodata_start[], rodata_end[], data_start[];
    extern char kernel_stack_bottom[];
    uint64_t phys;

    kassert(!vmm_translate((uint64_t)rodata_end, &phys));           // Guard-Seite des Kernel-Stacks
    kassert(!vmm_translate(0, &phys));                               // untere Hälfte
    // W^X: nichts ist gleichzeitig beschreibbar und ausführbar — auch nicht über die HHDM
    expect_flags(text_start, VMM_EXEC, "Kernel-Code");
    expect_flags(rodata_start, 0, "Kernel-Konstanten");
    expect_flags(data_start, VMM_WRITE, "Kernel-Daten");
    expect_flags(kernel_stack_bottom, VMM_WRITE, "Kernel-Stack");
    kassert(vmm_translate((uint64_t)text_start, &phys));
    expect_flags(phys_to_virt(phys), 0, "Kernel-Code über die HHDM");

    // HHDM: eine frische Seite ist unter phys + HHDM erreichbar, beschreibbar, nicht ausführbar
    uint64_t page = pmm_alloc();
    kassert(page != 0);
    // vmm_map lehnt Unsinn ab: untere Hälfte, nicht-kanonisch, unausgerichtet, Flag-Bits in phys
    kassert(!vmm_map(0x400000, page, VMM_WRITE));
    kassert(!vmm_map(0x0000807fe0000000ULL, page, VMM_WRITE));
    kassert(!vmm_map(KHEAP_END - PAGE_SIZE + 8, page, VMM_WRITE));
    kassert(!vmm_map(KHEAP_END - PAGE_SIZE, page | 0x6, 0));
    expect_flags(phys_to_virt(page), VMM_WRITE, "HHDM");
    kassert(vmm_translate((uint64_t)phys_to_virt(page), &phys) && phys == page);
    pmm_free(page);
}

void mm_selftest(void) {
    pmm_test();
    vmm_test();
    heap_test();
    struct heap_stats hs = heap_stats();
    kprintf("  Selbsttest   PMM, Seitentabellen und Heap ok (%d Allokationen, %lu Slabs bleiben)\n",
            2 * NALLOCS - NALLOCS / 2, hs.slabs);
}
