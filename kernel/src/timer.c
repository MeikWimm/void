#include "timer.h"
#include "apic.h"
#include "cpu.h"
#include "idt.h"
#include "io.h"
#include "trace.h"
#include "panic.h"
#include "vm.h"
#include "kprintf.h"

#define PIT_HZ        1193182
#define CALIBRATE_MS  10
#define LAPIC_DIVIDE  16

static volatile uint64_t ticks;
static uint64_t tsc_hz, lapic_hz, tsc_at_init;

/*
 * PIT-Kanal 2 hängt eigentlich am PC-Lautsprecher. Über Port 0x61 kann man ihn
 * starten (Bit 0, "Gate") und seinen Ausgang lesen (Bit 5) — ganz ohne Interrupts.
 * pit_prepare lädt den Zähler bei geschlossenem Gate; in Modus 0 zählt er erst,
 * wenn pit_start das Gate öffnet.
 */
static void pit_prepare(uint16_t count) {
    uint8_t p61 = inb(0x61);
    outb(0x61, p61 & ~0x03);            // Gate aus, Lautsprecher aus
    outb(0x43, 0xB0);                   // Kanal 2, Low- dann High-Byte, Modus 0 (einmal herunterzählen)
    outb(0x42, count & 0xFF);
    outb(0x42, count >> 8);
}

static void pit_start(void) {
    outb(0x61, (inb(0x61) & ~0x02) | 0x01);   // Gate an: ab jetzt zählt er
}

/* Warten, bis Kanal 2 bei 0 ist (Bit 5 von Port 0x61). false = PIT antwortet nicht. */
static bool pit_done(void) {
    for (uint32_t i = 0; i < 20000000; i++) {   // großzügiges Limit: ein Port-Zugriff dauert ~1 µs
        if (inb(0x61) & 0x20) {
            return true;
        }
    }
    return false;
}

static void timer_irq(struct interrupt_frame *f) {
    (void)f;
    ticks++;    // EOI schickt interrupt_dispatch nach dem Handler
    vm_preempt = true;      // der laufende VM-Task soll beim nächsten Befehl abgeben
}

void timer_init(void) {
    // 1. Messen: APIC-Timer von 0xFFFFFFFF herunterzählen lassen, TSC mitlesen, PIT 10 ms warten
    lapic_write(LAPIC_TIMER_DIV, 0x3);              // Teiler 16 (Kodierung 0b011)
    lapic_write(LAPIC_LVT_TIMER, 1 << 16);          // maskiert, einmalig
    uint64_t f = irq_save();
    pit_prepare(PIT_HZ * CALIBRATE_MS / 1000);
    // Alle drei Uhren so gleichzeitig wie möglich starten
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFF);
    uint64_t t0 = rdtsc();
    pit_start();
    bool ok = pit_done();
    uint64_t t1 = rdtsc();
    uint32_t left = lapic_read(LAPIC_TIMER_CUR);
    irq_restore(f);
    lapic_write(LAPIC_TIMER_INIT, 0);               // anhalten
    if (!ok) {
        panic("timer: der PIT zählt nicht — ohne Maßstab lässt sich die Zeit nicht messen");
    }

    tsc_hz = (t1 - t0) * (1000 / CALIBRATE_MS);
    lapic_hz = (uint64_t)(0xFFFFFFFFu - left) * (1000 / CALIBRATE_MS);
    // Plausibel? Ein Startwert 0 würde den Timer stillschweigend anhalten.
    if (tsc_hz < 10000000 || lapic_hz / TIMER_HZ == 0 || lapic_hz / TIMER_HZ > 0xFFFFFFFFu) {
        panic("timer: Messung unplausibel (TSC %lu Hz, APIC-Timer %lu Hz)", tsc_hz, lapic_hz);
    }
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

static uint64_t world_offset;   // Etappe 15: die Uhr einer geladenen Welt läuft weiter, wo sie stand

uint64_t timer_now_us(void) {
    if (tsc_hz == 0) {
        return 0;
    }
    return trace_tsc_to_us(trace_now()) + world_offset;
}

void timer_world_skip(uint64_t us) {
    world_offset += us;
}

void timer_sleep_ms(uint64_t ms) {
    if (!irq_enabled()) {
        // Ohne Interrupts weckt uns kein Timer: stattdessen am TSC entlang warten
        uint64_t until = trace_now() + ms * (tsc_hz / 1000);
        while (trace_now() < until) {
            __asm__ volatile ("pause");
        }
        return;
    }
    // +1 Tick: der aktuelle Tick ist schon teilweise vorbei — sonst kann sleep(10) sofort zurückkehren
    uint64_t until = ticks + (ms * TIMER_HZ + 999) / 1000 + 1;
    kprintf_flush();        // was Interrupt-Handler eingereiht haben, vor dem Schlafen ausgeben
    for (;;) {
        __asm__ volatile ("cli");
        if (ticks >= until) {
            __asm__ volatile ("sti");
            return;
        }
        // "sti; hlt" direkt hintereinander: sti wirkt erst nach dem nächsten Befehl, ein
        // Interrupt genau dazwischen weckt also das hlt — kein verlorenes Aufwachen.
        __asm__ volatile ("sti; hlt");
    }
}
