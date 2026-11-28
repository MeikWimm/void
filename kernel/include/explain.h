#pragma once
#include <stdbool.h>
#include "trace.h"

/*
 * Schritt-für-Schritt-Modus ("step=1" auf der Kernel-Kommandozeile).
 *
 * Nach jeder Phase des Starts zeigt explain_step() eine Seite: was passiert
 * ist und warum, der Zustand, den man jetzt live sehen kann, und die
 * aufgezeichneten Ereignisse. Weiter geht es mit einer Taste (Tastatur im
 * QEMU-Fenster oder Terminal). Ohne step=1 tut explain_step() nichts.
 */

void explain_init(void);            // Kommandozeile lesen (nach boot_init und console_init)
bool explain_enabled(void);
void explain_step(enum phase p);
void explain_set_reclaimed(uint64_t bytes);    // für die Seite "Bootloader-Speicher zurückholen"
void explain_capture_vmm(void);                // direkt nach vmm_init: Limine- und void-Tabellen vergleichen
void explain_export(bool crashed);             // kompletten Trace als JSON über COM2 (für tools/trace.py)
