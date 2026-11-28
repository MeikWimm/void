/*
 * Linker-Skript für den void-Kernel.
 *
 * Der Kernel liegt in der "higher half": in den obersten 2 GiB des
 * virtuellen Adressraums (ab 0xffffffff80000000). Limine richtet das Paging
 * so ein, dass unser ELF genau dort landet. -mcmodel=kernel in den CFLAGS
 * passt dazu: der Compiler darf annehmen, dass aller Code und alle Daten in
 * diesem Bereich liegen.
 *
 * Die Symbole *_start / *_end markieren die Segmentgrenzen; vmm.c mappt den
 * Kernel damit Segment für Segment mit den passenden Rechten neu.
 */

OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)   /* entry.S: eigener Stack, dann kmain() */

/*
 * Ein ELF-Segment pro Berechtigung: R (Requests), RX (Code), R (Konstanten),
 * RW (Kernel-Stack), RW (Daten). Limine mappt jedes Segment mit genau diesen
 * Rechten; Lücken zwischen Segmenten bleiben ungemappt.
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

    rodata_start = .;
    .rodata : {
        *(.rodata .rodata.*)
    } :rodata

    . = ALIGN(CONSTANT(MAXPAGESIZE));
    rodata_end = .;

    /*
     * Guard-Seite: eine Seite Lücke, die nie gemappt wird. Läuft der
     * Kernel-Stack darüber über, gibt es sofort einen Page Fault.
     */
    . += CONSTANT(MAXPAGESIZE);

    .kstack (NOLOAD) : {
        *(.kstack)
    } :stack

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    data_start = .;
    .data : {
        *(.data .data.*)
    } :data

    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data

    /*
     * Diese Sektionen erzeugt der Linker selbst (für PIC-Code und "ifuncs").
     * Bei uns müssen sie leer sein — sonst lägen Daten im Kernel, die vmm.c
     * nicht kennt. Lieber den Build abbrechen als später rätseln.
     */
    .got : { *(.got) *(.got.plt) *(.igot.plt) } :data
    .plt : { *(.plt) *(.iplt) } :data
    .rela.dyn : { *(.rela.*) } :data
    ASSERT(SIZEOF(.got) == 0 && SIZEOF(.plt) == 0 && SIZEOF(.rela.dyn) == 0,
           "GOT/PLT/Relocations im Kernel - Code ist nicht wie erwartet ohne PIC gebaut")

    . = ALIGN(CONSTANT(MAXPAGESIZE));
    kernel_end = .;

    /* Debug-Infos (für GDB und addr2line): stehen in der Datei, werden aber nicht geladen. */
    .debug_info     0 : { *(.debug_info) }
    .debug_abbrev   0 : { *(.debug_abbrev) }
    .debug_aranges  0 : { *(.debug_aranges) }
    .debug_line     0 : { *(.debug_line) }
    .debug_line_str 0 : { *(.debug_line_str) }
    .debug_str      0 : { *(.debug_str) }
    .debug_loclists 0 : { *(.debug_loclists) }
    .debug_rnglists 0 : { *(.debug_rnglists) }
    .debug_frame    0 : { *(.debug_frame) }
    .debug_loc      0 : { *(.debug_loc) }
    .debug_ranges   0 : { *(.debug_ranges) }
    .symtab         0 : { *(.symtab) }
    .strtab         0 : { *(.strtab) }
    .shstrtab       0 : { *(.shstrtab) }

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
    }
}
