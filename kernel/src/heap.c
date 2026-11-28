#include <stdbool.h>
#include "heap.h"
#include "cpu.h"
#include "kstring.h"
#include "mm.h"
#include "panic.h"
#include "pmm.h"
#include "vmm.h"

/* ===== Kleine Objekte: Slabs ================================================
 *
 * Ein Slab ist eine physische Seite (angesprochen über die HHDM):
 *
 *   +--------------+--------+--------+--------+-----
 *   | struct slab  | Objekt | Objekt | Objekt | ...
 *   +--------------+--------+--------+--------+-----
 *
 * Freie Objekte bilden eine verkettete Liste: die ersten 8 Byte eines freien
 * Objekts zeigen auf das nächste freie. kfree() findet den Slab-Kopf, indem
 * es die Adresse auf die Seitengrenze abrundet.
 *
 * Pro Größenklasse gibt es eine Liste der Slabs, die noch freie Objekte
 * haben ("partial"). Volle Slabs sind in keiner Liste — kmalloc findet so in
 * O(1) einen Platz, egal wie viele volle Slabs es gibt. Wird ein Slab ganz
 * leer, behalten wir höchstens einen pro Klasse als Reserve; alle weiteren
 * gehen an den PMM zurück (sonst wäre Speicher, der einmal für kleine Objekte
 * benutzt wurde, für immer verloren).
 *
 * Fehlererkennung: Freie Objekte werden (hinter dem Listenzeiger) mit 0xDD
 * gefüllt. kmalloc prüft das Muster — ist es verändert, hat jemand nach
 * kfree noch hineingeschrieben ("use after free").
 */

#define SLAB_MAGIC   0x534C4142u    // "SLAB"
#define POISON       0xDD
#define NCLASSES     7              // 16, 32, 64, 128, 256, 512, 1024
#define SMALL_MAX    1024
#define SLAB_HEADER  48             // sizeof(struct slab), auf 16 aufgerundet

struct slab {
    uint32_t     magic;
    uint16_t     size;          // Objektgröße
    uint16_t     free;          // freie Objekte
    uint16_t     total;         // Objekte insgesamt
    uint16_t     pad[3];
    struct slab *next;          // } doppelt verkettete "partial"-Liste
    struct slab *prev;          // } (nur Slabs mit freien Objekten)
    void        *freelist;      // erstes freies Objekt
};
_Static_assert(sizeof(struct slab) <= SLAB_HEADER, "Slab-Kopf zu groß");

static struct slab *partial[NCLASSES];      // Slabs mit mindestens einem freien Objekt
static bool          have_empty[NCLASSES];  // gibt es schon einen ganz leeren Reserve-Slab?
static struct heap_stats stats;

static int class_of(size_t size) {
    size_t s = 16;
    for (int c = 0; c < NCLASSES; c++, s <<= 1) {
        if (size <= s) {
            return c;
        }
    }
    return -1;
}

static void list_add(int cls, struct slab *s) {
    s->prev = NULL;
    s->next = partial[cls];
    if (s->next != NULL) {
        s->next->prev = s;
    }
    partial[cls] = s;
}

static void list_remove(int cls, struct slab *s) {
    if (s->prev != NULL) {
        s->prev->next = s->next;
    } else {
        partial[cls] = s->next;
    }
    if (s->next != NULL) {
        s->next->prev = s->prev;
    }
    s->next = s->prev = NULL;
}

static struct slab *slab_new(int cls) {
    uint64_t phys = pmm_alloc();
    if (phys == 0) {
        return NULL;
    }
    struct slab *s = phys_to_virt(phys);
    uint16_t size = (uint16_t)(16u << cls);
    s->magic = SLAB_MAGIC;
    s->size  = size;
    s->total = (uint16_t)((PAGE_SIZE - SLAB_HEADER) / size);
    s->free  = s->total;
    s->freelist = NULL;
    // Objekte rückwärts einhängen, damit die Liste vorne beginnt
    for (int i = s->total - 1; i >= 0; i--) {
        uint8_t *obj = (uint8_t *)s + SLAB_HEADER + (size_t)i * size;
        memset(obj, POISON, size);
        *(void **)obj = s->freelist;
        s->freelist = obj;
    }
    list_add(cls, s);
    stats.slabs++;
    return s;
}

/*
 * Ist `p` ein gültiger Zeiger auf ein Objekt in Slab `s`? Die Freiliste steht
 * in den ersten 8 Byte freier Objekte — wer nach kfree genau dort hineinschreibt,
 * verbiegt die Liste. Deshalb wird jeder Listenzeiger geprüft, bevor wir ihm folgen.
 */
static bool slab_contains(struct slab *s, void *p) {
    uint64_t off = (uint64_t)p - (uint64_t)s;
    return align_down((uint64_t)p, PAGE_SIZE) == (uint64_t)s
        && off >= SLAB_HEADER
        && (off - SLAB_HEADER) % s->size == 0
        && (off - SLAB_HEADER) / s->size < s->total;
}

static void *next_free(struct slab *s, void *obj) {
    void *next = *(void **)obj;
    if (next != NULL && !slab_contains(s, next)) {
        panic("Heap: Freiliste in Objekt %p (%u Byte) zerstört (zeigt auf %p) — nach kfree beschrieben?",
              obj, s->size, next);
    }
    return next;
}

static void check_poison(struct slab *s, uint8_t *obj) {
    for (size_t i = sizeof(void *); i < s->size; i++) {
        if (obj[i] != POISON) {
            panic("Heap: Objekt %p (%u Byte) wurde nach kfree beschrieben (Byte %lu = %#x)",
                  (void *)obj, s->size, i, obj[i]);
        }
    }
}

static void *small_alloc(int cls) {
    struct slab *s = partial[cls];
    if (s == NULL && (s = slab_new(cls)) == NULL) {
        return NULL;
    }
    if (s->free == s->total) {
        have_empty[cls] = false;    // der Reserve-Slab wird gerade benutzt
    }
    uint8_t *obj = s->freelist;
    check_poison(s, obj);
    s->freelist = next_free(s, obj);
    s->free--;
    if (s->free == 0) {
        list_remove(cls, s);        // voll: aus der Liste, kmalloc muss ihn nie mehr ansehen
    }
    stats.small_objects++;
    stats.small_bytes += s->size;
    return obj;
}

static void small_free(void *ptr) {
    struct slab *s = (struct slab *)align_down((uint64_t)ptr, PAGE_SIZE);
    uint64_t phys;
    if (!vmm_translate((uint64_t)s, &phys)) {
        panic("kfree(%p): Adresse ist nicht gemappt — kein Heap-Zeiger", ptr);
    }
    if (s->magic != SLAB_MAGIC) {
        panic("kfree(%p): kein Heap-Zeiger (kein Slab-Kopf auf der Seite)", ptr);
    }
    if (!slab_contains(s, ptr)) {
        panic("kfree(%p): zeigt nicht auf den Anfang eines Objekts", ptr);
    }
    for (void *f = s->freelist; f != NULL; f = next_free(s, f)) {
        if (f == ptr) {
            panic("kfree(%p): doppelt freigegeben", ptr);
        }
    }
    int cls = class_of(s->size);
    memset(ptr, POISON, s->size);
    *(void **)ptr = s->freelist;
    s->freelist = ptr;
    s->free++;
    stats.small_objects--;
    stats.small_bytes -= s->size;

    if (s->free == 1) {
        list_add(cls, s);           // war voll, hat jetzt wieder Platz
    }
    if (s->free == s->total) {
        if (!have_empty[cls]) {
            have_empty[cls] = true; // einen leeren Slab als Reserve behalten
        } else {
            list_remove(cls, s);    // weitere leere Slabs: zurück an den PMM
            s->magic = 0;
            pmm_free(phys);
            stats.slabs--;
        }
    }
}

/* ===== Große Objekte ========================================================
 *
 *   | Kopf + Lücke ... Objekt | Guard (ungemappt) |
 *   ^ Seitenanfang      ^ ptr ^ Seitenende
 *
 * Das Objekt liegt rechtsbündig (auf 16 Byte) vor der Guard-Seite: wer über
 * das Ende hinausschreibt, löst sofort einen Page Fault aus. Der Kopf steht
 * direkt vor dem Objekt. Virtuelle Adressen werden nie wiederverwendet; nach
 * kfree sind die Seiten ungemappt, ein späterer Zugriff fällt also auf.
 */

#define LARGE_MAGIC 0x4C415247u     // "LARG"

struct large_header {
    uint32_t magic;
    uint32_t pages;
    uint64_t size;
};

static uint64_t heap_next = KHEAP_BASE;

static void *large_alloc(size_t size) {
    // Erst die Größe prüfen, dann rechnen: bei riesigen Werten würde align_up
    // überlaufen und eine winzige Seitenzahl liefern (kmalloc(SIZE_MAX) == 1 Seite!).
    uint64_t space = KHEAP_END - heap_next;
    if (size > space || space - size < 2 * PAGE_SIZE + 64) {
        return NULL;
    }
    size_t need  = align_up(size, 16) + sizeof(struct large_header);
    size_t pages = align_up(need, PAGE_SIZE) / PAGE_SIZE;
    if (pages > pmm_stats().free_pages) {
        return NULL;    // gar nicht erst anfangen, wenn es sicher nicht reicht
    }
    uint64_t base = heap_next;
    for (size_t i = 0; i < pages; i++) {
        uint64_t phys = pmm_alloc();
        if (phys == 0 || !vmm_map(base + i * PAGE_SIZE, phys, VMM_WRITE)) {
            // kein Speicher (für die Seite oder eine Seitentabelle): alles zurückgeben
            if (phys != 0) {
                pmm_free(phys);
            }
            for (size_t j = 0; j < i; j++) {
                pmm_free(vmm_unmap(base + j * PAGE_SIZE));
            }
            return NULL;
        }
    }
    heap_next = base + (pages + 1) * PAGE_SIZE;       // + 1: Guard-Seite bleibt frei

    uint8_t *end = (uint8_t *)(base + pages * PAGE_SIZE);
    uint8_t *ptr = end - align_up(size, 16);
    struct large_header *h = (struct large_header *)ptr - 1;
    h->magic = LARGE_MAGIC;
    h->pages = (uint32_t)pages;
    h->size  = size;
    stats.large_objects++;
    stats.large_pages += pages;
    return ptr;
}

static void large_free(void *ptr) {
    uint64_t phys;
    struct large_header *h = (struct large_header *)ptr - 1;
    if (((uint64_t)ptr & 15) != 0 || !vmm_translate((uint64_t)h, &phys)) {
        panic("kfree(%p): kein gültiger Heap-Zeiger (oder schon freigegeben)", ptr);
    }
    if (h->magic != LARGE_MAGIC) {
        panic("kfree(%p): kein Kopf vor dem Objekt — fremder Zeiger oder Speicher überschrieben", ptr);
    }
    // Das Objekt endet genau an der Guard-Seite; der Anfang liegt `pages` Seiten davor.
    uint32_t pages = h->pages;
    uint64_t end   = (uint64_t)ptr + align_up(h->size, 16);
    uint64_t base  = end - (uint64_t)pages * PAGE_SIZE;
    if (end % PAGE_SIZE != 0 || pages == 0 || base < KHEAP_BASE || base > (uint64_t)h) {
        panic("kfree(%p): Kopf des großen Objekts ist beschädigt (pages=%u, size=%lu)",
              ptr, pages, h->size);
    }
    h->magic = 0;   // falls doch noch jemand einen alten Zeiger hat: kein gültiger Kopf mehr
    for (uint32_t i = 0; i < pages; i++) {
        pmm_free(vmm_unmap(base + (uint64_t)i * PAGE_SIZE));
    }
    stats.large_objects--;
    stats.large_pages -= pages;
}

/* ===== Schnittstelle ======================================================= */

void heap_init(void) {
    // Nichts vorzubereiten: Slabs und große Objekte entstehen bei Bedarf.
    // (Page Faults im Heap-Bereich erklärt vmm.c: Guard-Seite oder freigegeben.)
}

void *kmalloc(size_t size) {
    if (size == 0) {
        size = 1;
    }
    // Interrupts aus, solange Freilisten und Slab-Listen verändert werden
    uint64_t f = irq_save();
    void *p = size <= SMALL_MAX ? small_alloc(class_of(size)) : large_alloc(size);
    irq_restore(f);
    return p;
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p != NULL) {
        memset(p, 0, size);
    }
    return p;
}

void kfree(void *ptr) {
    if (ptr == NULL) {
        return;
    }
    uint64_t a = (uint64_t)ptr;
    uint64_t f = irq_save();
    if (a >= KHEAP_BASE && a < KHEAP_END) {
        large_free(ptr);
    } else if (a >= hhdm_offset && a < KHEAP_BASE) {
        small_free(ptr);
    } else {
        panic("kfree(%p): Adresse liegt nicht im Heap", ptr);
    }
    irq_restore(f);
}

bool heap_slab_info(const void *ptr, unsigned *objsize, unsigned *total, unsigned *nfree, unsigned *index) {
    uint64_t a = (uint64_t)ptr, phys;
    if (a < hhdm_offset || a >= KHEAP_BASE || !vmm_translate(a, &phys)) {
        return false;
    }
    struct slab *s = (struct slab *)align_down(a, PAGE_SIZE);
    if (s->magic != SLAB_MAGIC) {
        return false;
    }
    *objsize = s->size;
    *total = s->total;
    *nfree = s->free;
    *index = (unsigned)(((uint64_t)ptr - (uint64_t)s - SLAB_HEADER) / s->size);
    return true;
}

struct heap_stats heap_stats(void) {
    return stats;
}
