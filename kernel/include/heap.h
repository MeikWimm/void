#pragma once
#include <stddef.h>
#include <stdint.h>

/*
 * Kernel-Heap: kmalloc / kfree.
 *
 *   klein (<= 1024 Byte): Größenklassen 16, 32, ... 1024 in "Slabs" — je eine
 *                         4-KiB-Seite voller gleich großer Objekte
 *   groß  (> 1024 Byte):  eigene Seiten im Heap-Bereich, rechtsbündig vor
 *                         einer ungemappten Guard-Seite
 *
 * Alle Zeiger sind mindestens 16-Byte-ausgerichtet. Fehler wie doppeltes
 * Freigeben oder ein fremder Zeiger führen zu einer Panic mit Erklärung.
 */

void  heap_init(void);
void *kmalloc(size_t size);     // NULL, wenn kein Speicher mehr da ist
void *kzalloc(size_t size);     // wie kmalloc, aber mit Nullen gefüllt
void  kfree(void *ptr);         // kfree(NULL) ist erlaubt

struct heap_stats {
    uint64_t small_objects;     // belegte kleine Objekte
    uint64_t small_bytes;       // ... und ihre Größe (aufgerundet auf die Klasse)
    uint64_t slabs;             // Seiten für kleine Objekte
    uint64_t large_objects;
    uint64_t large_pages;
};
struct heap_stats heap_stats(void);

/* Für den Schritt-Modus: Daten des Slabs, in dem ein kleines Objekt liegt (false = kein Slab). */
#include <stdbool.h>
bool heap_slab_info(const void *ptr, unsigned *objsize, unsigned *total, unsigned *nfree, unsigned *index);
