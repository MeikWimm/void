#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "vm.h"

/*
 * Programme beim Start: alle aus programs.tar prüfen, die Beispiele laufen
 * lassen und zeigen, dass Fehler in Programmen den Kernel nicht berühren.
 */

#define VMBOOT_MAX 128     // so viele wie initrd.c Dateien kennt

struct vmboot_result {
    char     name[48];
    bool     verified;
    char     error[128];        // Grund der Ablehnung bzw. des Abbruchs
    uint16_t nfuncs;
    uint32_t ninstr, mem_size;
    bool     ran;
    enum vm_status status;
    int64_t  exit_code;
    uint64_t executed, us;      // ausgeführte Anweisungen, Laufzeit
    char     where[48];         // Funktion + Byte des Abbruchs
};

void vmboot_run_all(void);
size_t vmboot_count(void);
const struct vmboot_result *vmboot_get(size_t i);

/* Ein Programm interaktiv starten (Boot-Option run=NAME), Konsole + Uhr als Handles. */
bool vmboot_run_interactive(const char *name);

/* Für den Schritt-Modus: hello.vbc laden und seine ersten Anweisungen mitschneiden. */
struct vm_task *vmboot_trace_hello(void);
