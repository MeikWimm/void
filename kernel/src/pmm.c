#include "pmm.h"
#include "boot.h"
#include "cpu.h"
#include "kstring.h"
#include "mm.h"
#include "panic.h"
#include "trace.h"

/*
 * Bitmap-Allocator: ein Bit pro physischer Seite, 1 = belegt, 0 = frei.
 * Bei 256 MiB RAM sind das 65536 Seiten = 8 KiB Bitmap.
 *
 * Gesucht wird wortweise (64 Seiten auf einmal): ein Wort != 0xFFFF...
 * enthält mindestens eine freie Seite, __builtin_ctzll findet sie in einem
 * Befehl. `hint` merkt sich, wo zuletzt etwas frei war ("next fit"), damit
 * wir nicht jedes Mal vorne anfangen.
 *
 * Die Bitmap selbst liegt am Anfang des ersten passenden freien Bereichs
 * und wird über die HHDM angesprochen.
 */

static uint64_t *bitmap;        // 1 = belegt, 0 = frei
static uint64_t *managed;       // 1 = diese Seite verwaltet der PMM überhaupt (war mal frei)
static uint64_t  npages;        // Seiten, die die Bitmap abdeckt (0 .. höchste Adresse)
static uint64_t  nwords;
static uint64_t  hint;          // Wortindex für die nächste Suche
static uint64_t  total_pages, free_pages;
static uint64_t  bitmap_size;

static inline bool test_bit(uint64_t page)  { return bitmap[page / 64] & (1ULL << (page % 64)); }
static inline void set_bit(uint64_t page)   { bitmap[page / 64] |=  (1ULL << (page % 64)); }
static inline void clear_bit(uint64_t page) { bitmap[page / 64] &= ~(1ULL << (page % 64)); }
static inline bool is_managed(uint64_t page) { return managed[page / 64] & (1ULL << (page % 64)); }

/* [base, base+len) als frei markieren — nur ganze Seiten, Seite 0 nie. */
static uint64_t free_range(uint64_t base, uint64_t len) {
    uint64_t first = align_up(base, PAGE_SIZE) / PAGE_SIZE;
    uint64_t last  = align_down(base + len, PAGE_SIZE) / PAGE_SIZE;   // exklusiv
    uint64_t n = 0;
    for (uint64_t p = first; p < last && p < npages; p++) {
        if (p == 0) {
            continue;   // physische Seite 0 nie vergeben: 0 bedeutet "kein Speicher"
        }
        if (test_bit(p)) {
            clear_bit(p);
            managed[p / 64] |= 1ULL << (p % 64);
            n++;
        }
    }
    free_pages += n;
    total_pages += n;
    return n;
}

static void mark_used(uint64_t base, uint64_t len) {
    for (uint64_t a = align_down(base, PAGE_SIZE); a < base + len; a += PAGE_SIZE) {
        uint64_t p = a / PAGE_SIZE;
        if (p < npages && !test_bit(p)) {
            set_bit(p);
            managed[p / 64] &= ~(1ULL << (p % 64));    // gehört dem PMM selbst, nie freigeben
            free_pages--;
            total_pages--;
        }
    }
}

void pmm_init(void) {
    // 1. Wie groß muss die Bitmap sein? Bis zur höchsten Adresse, die wir je verwalten.
    uint64_t top = 0;
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        // ACPI-Speicher mitzählen: er kann später ebenfalls mit pmm_reclaim() dazukommen.
        if (r->type == LIMINE_MEMMAP_USABLE || r->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE
            || r->type == LIMINE_MEMMAP_ACPI_RECLAIMABLE) {
            if (r->base + r->length > top) {
                top = r->base + r->length;
            }
        }
    }
    npages = top / PAGE_SIZE;
    nwords = (npages + 63) / 64;
    // zwei Bitmaps hintereinander: "belegt" und "verwaltet"
    uint64_t bitmap_bytes = align_up(2 * nwords * 8, PAGE_SIZE);

    // 2. Platz für die Bitmap im ersten freien Bereich, der groß genug ist (nicht ab Seite 0).
    for (size_t i = 0; i < boot_memmap_count() && bitmap == NULL; i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        uint64_t base = r->base == 0 ? PAGE_SIZE : r->base;
        if (r->type == LIMINE_MEMMAP_USABLE && r->base + r->length >= base + bitmap_bytes) {
            bitmap = phys_to_virt(base);
        }
    }
    if (bitmap == NULL) {
        panic("kein Platz für die PMM-Bitmap (%lu Byte)", bitmap_bytes);
    }

    // 3. Erst alles belegt, dann die freien Bereiche freigeben, dann die Bitmap selbst wieder belegen.
    managed = bitmap + nwords;
    memset(bitmap, 0xFF, nwords * 8);
    memset(managed, 0, nwords * 8);
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        if (r->type == LIMINE_MEMMAP_USABLE) {
            free_range(r->base, r->length);
        }
    }
    mark_used(virt_to_phys_hhdm(bitmap), bitmap_bytes);
    bitmap_size = bitmap_bytes;
    TRACE(TC_MEM, "PMM: Bitmap (%lu Byte) bei phys %#lx, deckt %lu Seiten ab, %lu frei",
          bitmap_bytes, virt_to_phys_hhdm(bitmap), npages, free_pages);
}

void pmm_bitmap_info(uint64_t *phys, uint64_t *bytes, uint64_t *pages) {
    *phys  = virt_to_phys_hhdm(bitmap);
    *bytes = bitmap_size;
    *pages = npages;
}

uint64_t pmm_reclaim(uint64_t type) {
    uint64_t pages = 0;
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        if (r->type == type) {
            pages += free_range(r->base, r->length);
        }
    }
    TRACE(TC_MEM, "PMM: %lu Seiten von Typ %lu zurückgeholt", pages, type);
    return pages * PAGE_SIZE;
}

static uint64_t alloc_unlocked(void) {
    for (uint64_t n = 0; n < nwords; n++) {
        uint64_t w = (hint + n) % nwords;
        if (bitmap[w] != ~0ULL) {
            uint64_t bit = __builtin_ctzll(~bitmap[w]);   // erstes 0-Bit = erste freie Seite
            uint64_t page = w * 64 + bit;
            if (page >= npages) {
                continue;   // Rest im letzten Wort hinter dem Ende
            }
            set_bit(page);
            free_pages--;
            hint = w;
            return page * PAGE_SIZE;
        }
    }
    return 0;
}

uint64_t pmm_alloc_zero(void) {
    uint64_t phys = pmm_alloc();
    if (phys != 0) {
        memset(phys_to_virt(phys), 0, PAGE_SIZE);
    }
    return phys;
}

static uint64_t alloc_contig_unlocked(size_t count) {
    if (count == 0) {
        return 0;
    }
    uint64_t run = 0;
    for (uint64_t p = 1; p < npages; p++) {
        run = test_bit(p) ? 0 : run + 1;
        if (run == count) {
            uint64_t first = p - count + 1;
            for (uint64_t q = first; q <= p; q++) {
                set_bit(q);
            }
            free_pages -= count;
            return first * PAGE_SIZE;
        }
    }
    return 0;
}

static void free_unlocked(uint64_t phys) {
    uint64_t page = phys / PAGE_SIZE;
    if (phys % PAGE_SIZE != 0 || page == 0 || page >= npages || !is_managed(page)) {
        panic("pmm_free: %p ist keine vom PMM vergebene Seite", (void *)phys);
    }
    if (!test_bit(page)) {
        panic("pmm_free: Seite %p ist schon frei (doppeltes Freigeben?)", (void *)phys);
    }
    clear_bit(page);
    free_pages++;
}

/*
 * Öffentliche Funktionen: Interrupts für die Dauer der Bitmap-Änderung aus.
 * Sonst könnte ein Interrupt-Handler, der selbst Speicher holt, mitten in
 * eine halb geänderte Bitmap greifen (gleiche Seite zweimal vergeben).
 */
uint64_t pmm_alloc(void) {
    uint64_t f = irq_save();
    uint64_t phys = alloc_unlocked();
    irq_restore(f);
    return phys;
}

uint64_t pmm_alloc_contig(size_t count) {
    uint64_t f = irq_save();
    uint64_t phys = alloc_contig_unlocked(count);
    irq_restore(f);
    return phys;
}

void pmm_free(uint64_t phys) {
    uint64_t f = irq_save();
    free_unlocked(phys);
    irq_restore(f);
}

void pmm_free_contig(uint64_t phys, size_t count) {
    for (size_t i = 0; i < count; i++) {
        pmm_free(phys + i * PAGE_SIZE);
    }
}

struct pmm_stats pmm_stats(void) {
    return (struct pmm_stats){ .total_pages = total_pages, .free_pages = free_pages };
}
