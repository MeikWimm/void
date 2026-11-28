#pragma once

/*
 * GDT — Global Descriptor Table.
 *
 * Im 64-Bit-Modus ist Segmentierung praktisch abgeschaltet (Basis 0, kein
 * Limit), aber die CPU verlangt trotzdem gültige Segmente für Code und Daten,
 * und das TSS (siehe gdt.c) wird ebenfalls über die GDT eingetragen.
 *
 * void braucht nur Kernel-Segmente: Programme laufen in der VM, nicht in
 * Ring 3 — es gibt also keine User-Segmente.
 */

#define GDT_KERNEL_CODE 0x08
#define GDT_KERNEL_DATA 0x10
#define GDT_TSS         0x18

/* Interrupt-Stack-Table-Indizes (1..7) für Notfälle mit eigenem Stack. */
#define IST_DOUBLE_FAULT  1
#define IST_NMI           2
#define IST_MACHINE_CHECK 3

void gdt_init(void);

/* IST-Stack `ist` (1..7) auf einen neuen Stack umsetzen (vmm.c: Stacks mit Guard-Seite). */
void gdt_set_ist(int ist, void *stack_top);
