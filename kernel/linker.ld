/*
 * Linker-Skript für den void-Kernel.
 *
 * Der Kernel liegt in der "higher half": in den obersten 2 GiB des
 * virtuellen Adressraums (ab 0xffffffff80000000). Limine richtet das Paging
 * so ein, dass unser ELF genau dort landet. -mcmodel=kernel in den CFLAGS
 * passt dazu: der Compiler darf annehmen, dass aller Code und alle Daten in
 * diesem Bereich liegen.
 */

OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)   /* entry.S: eigener Stack, dann kmain() */

/*
 * Ein ELF-Segment pro Berechtigung: R (Requests), RX (Code), R (Konstanten),
 * RW (Kernel-Stack), RW (Daten). Limine mappt jedes Segment mit genau diesen
 * Rechten — darauf baut der Überlaufschutz des Stacks (siehe entry.S).
 */
PHDRS
{
    limine_requests PT_LOAD FLAGS(4);
    text            PT_LOAD FLAGS(5);
    rodata          PT_LOAD FLAGS(4);
    stack           PT_LOAD FLAGS(6);
    data            PT_LOAD FLAGS(6);
}

SECTIONS
{
    . = 0xffffffff80000000;

    kernel_start = .;

    /* Limine durchsucht diesen Bereich nach Requests (zwischen Start- und End-Marker). */
    .limine_requests : {
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :limine_requests

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    .text : {
        text_start = .;
        *(.text .text.*)
        text_end = .;
    } :text

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    .rodata : {
        *(.rodata .rodata.*)
    } :rodata

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    /* Kernel-Stack: direkt über .rodata, damit ein Überlauf dort gegen eine schreibgeschützte Seite läuft. */
    .kstack (NOLOAD) : {
        *(.kstack)
    } :stack

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    .data : {
        *(.data .data.*)
    } :data

    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data

    kernel_end = .;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
    }
}
