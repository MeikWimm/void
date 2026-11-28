/*
 * Einstiegspunkt des Kernels.
 *
 * Limine springt hierher mit einem Stack, der in "bootloader-reclaimable"
 * Speicher liegt — also Speicher, den wir später (Etappe 3) zurückholen und
 * neu vergeben wollen. Deshalb wechseln wir als Allererstes auf einen eigenen
 * Stack und rufen erst dann kmain() auf.
 *
 * Der Stack liegt in einer eigenen Sektion .kstack. Das Linker-Skript lässt
 * darunter eine Seite Lücke, die nie gemappt wird ("Guard-Seite"). Läuft der
 * Stack über, gibt es sofort einen Page Fault statt stiller Zerstörung von
 * Kernel-Daten.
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
    mov [rip + boot_entry_rsp], rsp     // Limines Stack merken (für den Schritt-Modus)
    pushfq                              // RFLAGS sichern, bevor "xor" unten die Flags ändert
    pop qword ptr [rip + boot_entry_rflags]
    lea rsp, [rip + kernel_stack_top]   // eigener Stack (wächst nach unten)
    xor ebp, ebp                        // rbp = 0 beendet die Stack-Trace-Kette
    call kmain                          // kehrt nie zurück ...
1:  cli                                 // ... falls doch: anhalten
    hlt
    jmp 1b
