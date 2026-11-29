#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * IDT — Interrupt Descriptor Table: 256 Einträge, einer pro "Vektor".
 *   0–31    CPU-Exceptions (Division durch 0, Page Fault, ...)
 *   32–255  frei für Hardware-Interrupts (Timer, Tastatur, ...) — ab Etappe 4
 *
 * Jeder Vektor springt in einen kleinen Assembler-Stub (isr.S), der alle
 * Register sichert und dann interrupt_dispatch() mit einem Zeiger auf diese
 * struct aufruft. Ein Handler darf die Werte ändern — sie werden beim
 * Rücksprung (iretq) wieder geladen.
 */
struct interrupt_frame {
    // von isr.S gesichert (r15 zuletzt gepusht => niedrigste Adresse)
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    // von isr.S gepusht
    uint64_t vector;
    uint64_t error_code;    // von der CPU bei manchen Exceptions, sonst 0 aus dem Stub
    // von der CPU gepusht
    uint64_t rip, cs, rflags, rsp, ss;
};

typedef void (*interrupt_handler)(struct interrupt_frame *frame);

void idt_init(void);
bool in_interrupt(void);             // läuft gerade ein Handler für einen Hardware-Interrupt?
void idt_set_handler(uint8_t vector, interrupt_handler handler);
uint64_t idt_spurious_count(void);   // Phantom-Interrupts (APIC 0xFF, alter PIC)
