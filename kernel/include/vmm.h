#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * VMM — Virtual Memory Manager: verwaltet die Seitentabellen.
 *
 * x86_64 übersetzt virtuelle Adressen in 4 Stufen. Jede Stufe ist eine
 * 4-KiB-Tabelle mit 512 Einträgen à 8 Byte; jeweils 9 Bit der Adresse
 * wählen den Eintrag:
 *
 *   Bits 47–39  PML4  (Page Map Level 4)        -> je Eintrag 512 GiB
 *   Bits 38–30  PDPT  (Page Directory Pointer)   -> je Eintrag 1 GiB
 *   Bits 29–21  PD    (Page Directory)           -> je Eintrag 2 MiB  (oder eine 2-MiB-Seite)
 *   Bits 20–12  PT    (Page Table)               -> je Eintrag 4 KiB  (eine Seite)
 *   Bits 11–0   Offset innerhalb der Seite
 *
 * CR3 enthält die physische Adresse der PML4.
 */

/* Flags für vmm_map — ohne Flag: nur lesbar, nicht ausführbar. */
#define VMM_WRITE  (1u << 0)
#define VMM_EXEC   (1u << 1)
#define VMM_WC     (1u << 2)    // Write-Combining (für den Framebuffer)
#define VMM_UC     (1u << 3)    // ungecacht (für Geräteregister wie APIC: jeder Zugriff muss ankommen)

void vmm_init(void);    // eigene Tabellen bauen, CR3 umschalten, IST-Stacks mit Guards

bool     vmm_map(uint64_t virt, uint64_t phys, unsigned flags);   // eine 4-KiB-Seite; false = schon belegt / kein Speicher
uint64_t vmm_unmap(uint64_t virt);                                // Rückgabe: physische Adresse oder 0
bool     vmm_translate(uint64_t virt, uint64_t *phys);            // false = nicht gemappt
bool     vmm_query(uint64_t virt, uint64_t *phys, unsigned *flags); // wie translate, plus VMM_WRITE/VMM_EXEC
/* Geräteregister (MMIO) ungecacht über ihre HHDM-Adresse erreichbar machen — auch mehrere Seiten.
   NULL: liegt außerhalb der HHDM oder ist nicht mappbar. *cached: war schon gecacht gemappt. */
void    *vmm_map_mmio(uint64_t phys, uint64_t len, bool *cached);
uint64_t vmm_pt_pages(void);                                      // Seiten für Seitentabellen (Statistik)

/* Für den Schritt-Modus: in beliebigen Tabellen nachsehen (auch Limines, solange es sie gibt). */
bool     vmm_lookup_in(uint64_t root, uint64_t virt, uint64_t *phys, unsigned *flags, uint64_t *size);
uint64_t vmm_root(void);
uint64_t vmm_limine_root(void);
struct vmm_stats {
    uint64_t pt_pages, maps_2m, maps_4k;
};
struct vmm_stats vmm_stats(void);

/*
 * Einen Kernel-Stack mit `pages` Seiten anlegen, darunter eine ungemappte
 * Guard-Seite. Rückgabe: oberes Ende (Stacks wachsen nach unten).
 */
void *vmm_alloc_stack(size_t pages, const char *name);

/* Einen virtuellen Bereich benennen — für verständliche Page-Fault-Meldungen. */
void vmm_name_region(uint64_t start, uint64_t end, const char *name, bool is_guard);

/* Für exceptions.c: was wissen wir über diese Adresse? Gibt den Namen eines Guard-Bereichs zurück, sonst NULL. */
const char *vmm_guard_name(uint64_t addr);
void        vmm_explain(uint64_t addr);
