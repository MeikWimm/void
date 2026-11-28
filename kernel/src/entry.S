/*
 * Einstiegspunkt des Kernels.
 *
 * Limine springt hierher mit einem Stack, der in "bootloader-reclaimable"
 * Speicher liegt — also Speicher, den wir später (Etappe 3) zurückholen und
 * neu vergeben wollen. Deshalb wechseln wir als Allererstes auf einen eigenen
 * Stack und rufen erst dann kmain() auf.
 *
 * Der Stack liegt in einer eigenen Sektion .kstack, die das Linker-Skript
 * direkt über das schreibgeschützte .rodata legt. Läuft der Stack über, landet
 * der nächste Schreibzugriff dort -> Page Fault statt stiller Zerstörung von
 * Kernel-Daten. (Ein echter "Guard Page" folgt mit eigenem Paging in Etappe 3.)
 */

.intel_syntax noprefix

.section .kstack, "aw", @nobits
.balign 4096
.global kernel_stack_bottom, kernel_stack_top
kernel_stack_bottom:
    .skip 64 * 1024
kernel_stack_top:

.section .text
.global _start
_start:
    lea rsp, [rip + kernel_stack_top]   // eigener Stack (wächst nach unten)
    xor ebp, ebp                        // rbp = 0 beendet die Stack-Trace-Kette
    call kmain                          // kehrt nie zurück ...
1:  cli                                 // ... falls doch: anhalten
    hlt
    jmp 1b
