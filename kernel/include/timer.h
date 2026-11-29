#pragma once
#include <stdint.h>

/*
 * Zeit.
 *
 * Es gibt drei Uhren:
 *   - der PIT (Programmable Interval Timer, 1981): langsam, aber seine
 *     Frequenz ist genau bekannt (1.193.182 Hz) — unser Maßstab
 *   - der TSC (Time Stamp Counter): zählt CPU-Takte, sehr genau, aber wie
 *     schnell, sagt einem niemand
 *   - der Local-APIC-Timer: kann Interrupts auslösen, Frequenz unbekannt
 *
 * timer_init() misst TSC und APIC-Timer 10 ms lang gegen den PIT und stellt
 * dann einen periodischen Interrupt mit TIMER_HZ ein.
 */

#define TIMER_HZ 100

void     timer_init(void);
uint64_t timer_ticks(void);         // Interrupts seit timer_init
uint64_t timer_tsc_hz(void);        // gemessene TSC-Frequenz (0 = noch nicht gemessen)
uint64_t timer_lapic_hz(void);      // gemessene Frequenz des APIC-Timers (nach Teiler)
uint64_t timer_now_us(void);        // Mikrosekunden seit dem Start (über den TSC) — einer geladenen Welt: seit IHREM Start
void     timer_world_skip(uint64_t us);     // Etappe 15: Uhr vorstellen (nie zurück), wenn eine Welt geladen wird
void     timer_sleep_ms(uint64_t ms);   // schläft mit hlt (Interrupts müssen an sein)
