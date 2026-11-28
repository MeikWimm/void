#include "timer.h"
#include "apic.h"
#include "cpu.h"
#include "idt.h"
#include "io.h"
#include "trace.h"

#define PIT_HZ        1193182
#define CALIBRATE_MS  10
#define LAPIC_DIVIDE  16

static volatile uint64_t ticks;
static uint64_t tsc_hz, lapic_hz, tsc_at_init;

/*
 * Kanal 2 des PIT einmal von `count` herunterzählen lassen und warten, bis er
 * bei 0 ankommt. Kanal 2 hängt eigentlich am PC-Lautsprecher; über Port 0x61
 * kann man ihn starten (Bit 0, "Gate") und seinen Ausgang lesen (Bit 5) —
 * ganz ohne Interrupts.
 */
static void pit_wait(uint16_t count) {
    uint8_t p61 = inb(0x61);
    outb(0x61, (p61 & ~0x02) | 0x01);   // Gate an, Lautsprecher aus
    outb(0x43, 0xB0);                   // Kanal 2, Low- dann High-Byte, Modus 0 (einmal herunterzählen)
    outb(0x42, count & 0xFF);
    outb(0x42, count >> 8);
    // Gate kurz aus und wieder an: Zähler startet neu
    p61 = inb(0x61);
    outb(0x61, p61 & ~0x01);
    outb(0x61, p61 | 0x01);
    while (!(inb(0x61) & 0x20)) {
        // Bit 5 = Ausgang von Kanal 2: wird 1, wenn der Zähler 0 erreicht
    }
}

static void timer_irq(struct interrupt_frame *f) {
    (void)f;
    ticks++;    // EOI schickt interrupt_dispatch nach dem Handler
}

void timer_init(void) {
    // 1. Messen: APIC-Timer von 0xFFFFFFFF herunterzählen lassen, TSC mitlesen, PIT 10 ms warten
    lapic_write(LAPIC_TIMER_DIV, 0x3);              // Teiler 16 (Kodierung 0b011)
    lapic_write(LAPIC_LVT_TIMER, 1 << 16);          // maskiert, einmalig
    uint64_t f = irq_save();
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFF);
    uint64_t t0 = rdtsc();
    pit_wait(PIT_HZ * CALIBRATE_MS / 1000);
    uint64_t t1 = rdtsc();
    uint32_t left = lapic_read(LAPIC_TIMER_CUR);
    irq_restore(f);
    lapic_write(LAPIC_TIMER_INIT, 0);               // anhalten

    tsc_hz = (t1 - t0) * (1000 / CALIBRATE_MS);
    lapic_hz = (uint64_t)(0xFFFFFFFFu - left) * (1000 / CALIBRATE_MS);
    trace_set_tsc_hz(tsc_hz);
    TRACE(TC_INT, "Kalibriert gegen PIT (%lu ms): TSC %lu Hz, APIC-Timer %lu Hz (Teiler %lu)",
          (uint64_t)CALIBRATE_MS, tsc_hz, lapic_hz, (uint64_t)LAPIC_DIVIDE);

    // 2. Periodisch: alle lapic_hz / TIMER_HZ Zählschritte ein Interrupt auf VEC_TIMER
    idt_set_handler(VEC_TIMER, timer_irq);
    lapic_write(LAPIC_LVT_TIMER, VEC_TIMER | (1 << 17));    // Bit 17: periodisch
    lapic_write(LAPIC_TIMER_INIT, (uint32_t)(lapic_hz / TIMER_HZ));
    tsc_at_init = rdtsc();
    TRACE(TC_INT, "APIC-Timer periodisch: %lu Hz auf Vektor %#lx (Startwert %lu)",
          (uint64_t)TIMER_HZ, (uint64_t)VEC_TIMER, lapic_hz / TIMER_HZ);
}

uint64_t timer_ticks(void)    { return ticks; }
uint64_t timer_tsc_hz(void)   { return tsc_hz; }
uint64_t timer_lapic_hz(void) { return lapic_hz; }

uint64_t timer_now_us(void) {
    if (tsc_hz == 0) {
        return 0;
    }
    return trace_tsc_to_us(trace_now());
}

void timer_sleep_ms(uint64_t ms) {
    uint64_t until = ticks + (ms * TIMER_HZ + 999) / 1000;
    while (ticks < until) {
        __asm__ volatile ("hlt");   // schlafen bis zum nächsten Interrupt
    }
}
