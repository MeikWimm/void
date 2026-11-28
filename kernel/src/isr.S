/*
 * Interrupt-Einsprungpunkte (Interrupt Service Routines) für alle 256 Vektoren.
 *
 * Beim Interrupt pusht die CPU: ss, rsp, rflags, cs, rip — und bei manchen
 * Exceptions zusätzlich einen Fehlercode. Damit jedes Frame gleich aussieht,
 * pushen die Stubs ohne Fehlercode eine 0 als Platzhalter. Danach die
 * Vektornummer, und alle landen in isr_common.
 */

.intel_syntax noprefix

// Exceptions, bei denen die CPU selbst einen Fehlercode pusht.
// Achtung: ein *Software*-"int $13" (oder 8, 10–14, ...) pusht keinen
// Fehlercode — das Frame wäre dann um 8 Byte verschoben. Solche Befehle
// benutzen wir nie; sie wären ohnehin ein Fehler.
.macro ISR_STUB n
isr_stub_\n:
    .if (\n == 8) || (\n == 10) || (\n == 11) || (\n == 12) || (\n == 13) || (\n == 14) || (\n == 17) || (\n == 21) || (\n == 29) || (\n == 30)
    .else
        push 0                  // Platzhalter-Fehlercode
    .endif
    push \n                     // Vektornummer
    jmp isr_common
.endm

.macro ISR_ADDR n
    .quad isr_stub_\n
.endm

.section .text

isr_common:
    // Alle allgemeinen Register sichern — Reihenfolge passt zu struct interrupt_frame
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    // rsp ist hier 16-Byte-ausgerichtet: die CPU richtet vor dem Push aus,
    // danach kommen 22 Werte à 8 Byte (5 CPU + 2 Stub + 15 Register) = 176 = 11 * 16.
    mov rdi, rsp                // 1. Argument: struct interrupt_frame *

    // Ein künstliches Stack-Frame, damit Stack-Traces aus einem Handler heraus
    // durch den Interrupt hindurch bis in den unterbrochenen Code reichen:
    // "Rücksprungadresse" = unterbrochener RIP, "voriges rbp" = unterbrochener rbp.
    // (2 * 8 Byte mehr — die 16-Byte-Ausrichtung bleibt erhalten.)
    push qword ptr [rsp + 17 * 8]   // RIP liegt über 15 Registern + Vektor + Fehlercode
    push rbp
    mov rbp, rsp

    cld                         // ABI verlangt: Direction Flag gelöscht
    call interrupt_dispatch
    add rsp, 16                 // künstliches Frame wieder entfernen

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                 // Vektor + Fehlercode verwerfen
    iretq                       // rip, cs, rflags, rsp, ss zurückholen

// 256 Stubs erzeugen (.altmacro erlaubt %i = "Wert von i einsetzen")
.altmacro
.set i, 0
.rept 256
    ISR_STUB %i
    .set i, i + 1
.endr

// Tabelle mit den Adressen aller Stubs, für idt.c
.section .rodata
.align 8
.global isr_stub_table
isr_stub_table:
.set i, 0
.rept 256
    ISR_ADDR %i
    .set i, i + 1
.endr
