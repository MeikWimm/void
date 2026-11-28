#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * PMM — Physical Memory Manager.
 *
 * Verwaltet physische 4-KiB-Seiten ("Frames"). Weiß nur, welche frei sind,
 * nicht wer sie benutzt oder wo sie virtuell auftauchen — das ist Sache des
 * VMM (vmm.c). Rückgabe 0 heißt "kein Speicher": physische Seite 0 wird nie
 * vergeben.
 */

void     pmm_init(void);
uint64_t pmm_alloc(void);                 // eine Seite, Inhalt undefiniert
uint64_t pmm_alloc_zero(void);            // eine Seite, mit Nullen gefüllt
uint64_t pmm_alloc_contig(size_t pages);  // physisch zusammenhängend (für spätere Treiber/DMA)
void     pmm_free(uint64_t phys);
void     pmm_free_contig(uint64_t phys, size_t pages);

/* Bereiche eines Speicherkarten-Typs (z. B. Bootloader-Speicher) nachträglich freigeben. */
uint64_t pmm_reclaim(uint64_t limine_type);   // Rückgabe: Bytes

struct pmm_stats {
    uint64_t total_pages;   // vom PMM verwaltet (frei + benutzt)
    uint64_t free_pages;
};
struct pmm_stats pmm_stats(void);

/* Für den Schritt-Modus: wo liegt die Bitmap, wie groß, wie viele Seiten deckt sie ab? */
void pmm_bitmap_info(uint64_t *phys, uint64_t *bytes, uint64_t *pages);
