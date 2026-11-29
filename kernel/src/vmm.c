#include "vmm.h"
#include "boot.h"
#include "console.h"
#include "cpu.h"
#include "gdt.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "panic.h"
#include "pmm.h"
#include "trace.h"

/* --- Bits eines Seitentabellen-Eintrags ------------------------------------ */

#define PTE_PRESENT   (1ULL << 0)
#define PTE_WRITE     (1ULL << 1)
#define PTE_USER      (1ULL << 2)    // nie gesetzt: in void gibt es keinen Ring 3
#define PTE_PWT       (1ULL << 3)    // } zusammen mit PAT wählen diese drei Bits
#define PTE_PCD       (1ULL << 4)    // } einen der 8 Cache-Typen aus dem PAT-Register
#define PTE_ACCESSED  (1ULL << 5)
#define PTE_DIRTY     (1ULL << 6)
#define PTE_HUGE      (1ULL << 7)    // im PD: 2-MiB-Seite statt Verweis auf eine PT
#define PTE_PAT_4K    (1ULL << 7)    // in der PT: drittes PAT-Bit
#define PTE_PAT_2M    (1ULL << 12)   // im PD bei 2-MiB-Seiten: drittes PAT-Bit
#define PTE_NX        (1ULL << 63)   // nicht ausführbar
#define PTE_ADDR      0x000FFFFFFFFFF000ULL

#define SIZE_2M       (2ULL * 1024 * 1024)

/*
 * Limine richtet das PAT so ein, dass Eintrag 5 = Write-Combining ist.
 * Index 5 = 0b101 -> PAT-Bit = 1, PCD = 0, PWT = 1.
 */
#define PTE_WC_4K     (PTE_PAT_4K | PTE_PWT)
#define PTE_WC_2M     (PTE_PAT_2M | PTE_PWT)
/* PAT-Eintrag 3 = UC (ungecacht): Index 0b011 -> PCD = 1, PWT = 1, PAT-Bit = 0. */
#define PTE_UC        (PTE_PCD | PTE_PWT)

static uint64_t kernel_pml4;    // physische Adresse unserer PML4
static uint64_t pt_pages;       // Seiten, die für Seitentabellen belegt sind (Statistik/Selbsttest)
static uint64_t hhdm_top;       // höchste physische Adresse in der HHDM (für vmm_explain)
static bool     nx_supported;   // ohne NX-Unterstützung ist Bit 63 reserviert und darf nicht gesetzt werden
static uint64_t limine_root;    // Limines PML4 — nur bis zur Rückgewinnung gültig (für den Schritt-Modus)
static uint64_t maps_2m, maps_4k;

static inline uint64_t *table(uint64_t phys) {
    return phys_to_virt(phys & PTE_ADDR);
}

static inline unsigned idx(uint64_t virt, int level) {
    // level 4 = PML4, 3 = PDPT, 2 = PD, 1 = PT
    return (virt >> (12 + 9 * (level - 1))) & 0x1FF;
}

static uint64_t leaf_flags(unsigned flags, bool huge) {
    uint64_t f = PTE_PRESENT;
    if (flags & VMM_WRITE)                    f |= PTE_WRITE;
    if (!(flags & VMM_EXEC) && nx_supported)  f |= PTE_NX;
    if (flags & VMM_WC)                       f |= huge ? PTE_WC_2M : PTE_WC_4K;
    if (flags & VMM_UC)                       f |= PTE_UC;
    if (huge)                                 f |= PTE_HUGE;
    return f;
}

/* Ergebnis von map_in */
enum map_result {
    MAP_OK,         // neu eingetragen
    MAP_EXISTS,     // dort ist schon etwas gemappt (oder eine 2-MiB-Seite deckt es ab)
    MAP_NOMEM,      // kein Speicher für eine Seitentabelle
};

/*
 * Eintrag der nächsttieferen Tabelle holen; fehlt sie, eine neue (leere)
 * anlegen. Zwischenstufen bekommen großzügige Rechte (beschreibbar,
 * ausführbar) — die eigentliche Einschränkung steht im untersten Eintrag.
 * Rückgabe NULL: *res sagt warum (MAP_EXISTS = große Seite statt Tabelle).
 */
static uint64_t *next_level(uint64_t *tbl, unsigned i, bool create, enum map_result *res) {
    if (!(tbl[i] & PTE_PRESENT)) {
        if (!create) {
            *res = MAP_EXISTS;
            return NULL;
        }
        uint64_t phys = pmm_alloc_zero();
        if (phys == 0) {
            *res = MAP_NOMEM;
            return NULL;
        }
        pt_pages++;
        tbl[i] = phys | PTE_PRESENT | PTE_WRITE;
    }
    if (tbl[i] & PTE_HUGE) {
        *res = MAP_EXISTS;      // hier hängt schon eine große Seite, keine Tabelle
        return NULL;
    }
    return table(tbl[i]);
}

static inline void invlpg(uint64_t virt) {
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
}

/* Eine Seite (4 KiB oder 2 MiB) in die Tabellen unter `root` eintragen. */
static enum map_result map_in(uint64_t root, uint64_t virt, uint64_t phys, unsigned flags, bool huge) {
    enum map_result res = MAP_OK;
    uint64_t *pdpt = next_level(table(root), idx(virt, 4), true, &res);
    uint64_t *pd   = pdpt ? next_level(pdpt, idx(virt, 3), true, &res) : NULL;
    if (pd == NULL) {
        return res;
    }
    if (huge) {
        uint64_t *e = &pd[idx(virt, 2)];
        if (*e & PTE_PRESENT) {
            return MAP_EXISTS;      // schon eine Tabelle oder Seite da
        }
        *e = phys | leaf_flags(flags, true);
        maps_2m++;
        return MAP_OK;
    }
    uint64_t *pt = next_level(pd, idx(virt, 2), true, &res);
    if (pt == NULL) {
        return res;
    }
    uint64_t *e = &pt[idx(virt, 1)];
    if (*e & PTE_PRESENT) {
        return MAP_EXISTS;
    }
    *e = phys | leaf_flags(flags, false);
    maps_4k++;
    return MAP_OK;
}

/* Blatt-Eintrag einer Adresse finden (4 KiB, 2 MiB oder 1 GiB); NULL = nicht gemappt. */
static uint64_t *find_leaf(uint64_t root, uint64_t virt, uint64_t *page_size) {
    uint64_t *tbl = table(root);
    for (int level = 4; level >= 1; level--) {
        uint64_t *e = &tbl[idx(virt, level)];
        if (!(*e & PTE_PRESENT)) {
            return NULL;
        }
        if (level == 1 || ((level == 2 || level == 3) && (*e & PTE_HUGE))) {
            *page_size = 1ULL << (12 + 9 * (level - 1));
            return e;
        }
        tbl = table(*e);
    }
    return NULL;
}

/* Physische Adresse des Blatt-Eintrags — bei großen Seiten ohne das PAT-Bit (Bit 12). */
static uint64_t leaf_phys(uint64_t e, uint64_t page_size) {
    return e & PTE_ADDR & ~(page_size - 1);
}

/* Übersetzen in beliebigen Tabellen (auch Limines). */
static bool translate_in(uint64_t root, uint64_t virt, uint64_t *phys) {
    uint64_t size;
    uint64_t *e = find_leaf(root, virt, &size);
    if (e == NULL) {
        return false;
    }
    *phys = leaf_phys(*e, size) + (virt & (size - 1));
    return true;
}

bool vmm_map(uint64_t virt, uint64_t phys, unsigned flags) {
    // Nur ausgerichtete Adressen, nur die obere (kanonische) Hälfte: alles andere
    // ist ein Programmierfehler. Niedrige Bits in `phys` würden sonst als Flags
    // (z. B. "beschreibbar") in den Eintrag rutschen.
    if (virt % PAGE_SIZE != 0 || phys % PAGE_SIZE != 0 || (phys & ~PTE_ADDR) != 0
        || virt < 0xffff800000000000ULL) {
        return false;
    }
    uint64_t f = irq_save();
    enum map_result r = map_in(kernel_pml4, virt, phys, flags, false);
    invlpg(virt);
    irq_restore(f);
    return r == MAP_OK;
}

void *vmm_map_mmio(uint64_t phys, uint64_t len, bool *cached) {
    uint64_t start = align_down(phys, PAGE_SIZE);
    uint64_t end = align_up(phys + len, PAGE_SIZE);
    *cached = false;
    if (len == 0 || end <= start || end > KHEAP_BASE - hhdm_offset) {
        return NULL;    // läuft über oder ragt aus der HHDM hinaus (in den Heap)
    }
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t virt = p + hhdm_offset, have, size;
        unsigned flags;
        if (!vmm_translate(virt, &have)) {
            if (!vmm_map(virt, p, VMM_WRITE | VMM_UC)) {
                return NULL;
            }
        } else if (have != p) {
            return NULL;
        } else if (vmm_lookup_in(vmm_root(), virt, &have, &flags, &size) && !(flags & VMM_UC)) {
            // Schon (gecacht) über die HHDM gemappt — meist gleicht das die Firmware über
            // die MTRRs aus, aber verlassen sollte man sich darauf nicht.
            *cached = true;
        }
    }
    return phys_to_virt(phys);
}

static bool table_empty(const uint64_t *tbl) {
    for (int i = 0; i < 512; i++) {
        if (tbl[i] != 0) {
            return false;
        }
    }
    return true;
}

static uint64_t unmap_unlocked(uint64_t virt) {
    // Den Weg durch alle vier Stufen merken: entry[4] = PML4-Eintrag ... entry[1] = PT-Eintrag
    uint64_t *entry[5] = { 0 };
    uint64_t *tbl = table(kernel_pml4);
    for (int level = 4; level >= 1; level--) {
        entry[level] = &tbl[idx(virt, level)];
        if (!(*entry[level] & PTE_PRESENT)) {
            return 0;       // nicht gemappt
        }
        if (level > 1 && (*entry[level] & PTE_HUGE)) {
            return 0;       // Teil einer großen Seite (HHDM) — nicht unsere Sache
        }
        if (level > 1) {
            tbl = table(*entry[level]);
        }
    }
    uint64_t phys = *entry[1] & PTE_ADDR;
    *entry[1] = 0;
    invlpg(virt);   // die CPU hat die alte Übersetzung evtl. noch im TLB-Cache

    /*
     * Leere Seitentabellen zurückgeben, von unten nach oben (PT, dann PD, dann
     * PDPT; die PML4 bleibt). Sonst würde jeder Heap-Bereich, der einmal benutzt
     * wurde, für immer Tabellen belegen — Heap-Adressen werden ja nie
     * wiederverwendet. invlpg oben hat auch die gecachten Tabellen-Einträge
     * der CPU für diese Adresse verworfen.
     */
    for (int level = 2; level <= 4; level++) {
        uint64_t *child = table(*entry[level]);
        if (!table_empty(child)) {
            break;
        }
        uint64_t child_phys = *entry[level] & PTE_ADDR;
        *entry[level] = 0;
        invlpg(virt);
        pmm_free(child_phys);
        pt_pages--;
    }
    return phys;
}

uint64_t vmm_unmap(uint64_t virt) {
    uint64_t f = irq_save();
    uint64_t phys = unmap_unlocked(virt);
    irq_restore(f);
    return phys;
}

bool vmm_translate(uint64_t virt, uint64_t *phys) {
    return translate_in(read_cr3() & PTE_ADDR, virt, phys);
}

bool vmm_query(uint64_t virt, uint64_t *phys, unsigned *flags) {
    uint64_t size;
    uint64_t *e = find_leaf(read_cr3() & PTE_ADDR, virt, &size);
    if (e == NULL) {
        return false;
    }
    *phys  = leaf_phys(*e, size) + (virt & (size - 1));
    *flags = ((*e & PTE_WRITE) ? VMM_WRITE : 0) | ((*e & PTE_NX) ? 0 : VMM_EXEC);
    return true;
}

uint64_t vmm_pt_pages(void) {
    return pt_pages;
}

bool vmm_lookup_in(uint64_t root, uint64_t virt, uint64_t *phys, unsigned *flags, uint64_t *size) {
    uint64_t *e = find_leaf(root & PTE_ADDR, virt, size);
    if (e == NULL) {
        return false;
    }
    *phys  = leaf_phys(*e, *size) + (virt & (*size - 1));
    // Cache-Typ = PAT-Eintrag mit Index (PAT-Bit, PCD, PWT); das PAT-Bit sitzt bei 4 KiB auf Bit 7, sonst auf Bit 12
    uint64_t pat_bit = (*size == PAGE_SIZE) ? PTE_PAT_4K : PTE_PAT_2M;
    unsigned pat = ((*e & pat_bit) ? 4 : 0) | ((*e & PTE_PCD) ? 2 : 0) | ((*e & PTE_PWT) ? 1 : 0);
    *flags = ((*e & PTE_WRITE) ? VMM_WRITE : 0) | ((*e & PTE_NX) ? 0 : VMM_EXEC)
           | (pat == 5 ? VMM_WC : 0) | (pat == 3 || pat == 2 ? VMM_UC : 0);
    return true;
}

uint64_t vmm_root(void)        { return kernel_pml4; }
uint64_t vmm_limine_root(void) { return limine_root; }

struct vmm_stats vmm_stats(void) {
    return (struct vmm_stats){ .pt_pages = pt_pages, .maps_2m = maps_2m, .maps_4k = maps_4k };
}

/* --- Benannte Bereiche (für Fehlermeldungen) ------------------------------- */

#define MAX_NAMED 64
static struct {
    uint64_t    start, end;
    const char *name;
    bool        guard;
} named[MAX_NAMED];
static int nnamed;

void vmm_name_region(uint64_t start, uint64_t end, const char *name, bool is_guard) {
    if (nnamed < MAX_NAMED) {
        named[nnamed].start = start;
        named[nnamed].end   = end;
        named[nnamed].name  = name;
        named[nnamed].guard = is_guard;
        nnamed++;
    }
}

const char *vmm_guard_name(uint64_t addr) {
    for (int i = 0; i < nnamed; i++) {
        if (named[i].guard && addr >= named[i].start && addr < named[i].end) {
            return named[i].name;
        }
    }
    return NULL;
}

static const char *region_name(uint64_t addr, bool *guard) {
    for (int i = 0; i < nnamed; i++) {
        if (addr >= named[i].start && addr < named[i].end) {
            *guard = named[i].guard;
            return named[i].name;
        }
    }
    *guard = false;
    if (addr < 0x0000800000000000ULL)                    return "untere Hälfte (nie gemappt)";
    if (addr < 0xffff800000000000ULL)                    return "nicht-kanonisch";
    if (addr < KHEAP_BASE)                               return "HHDM";
    if (addr < KHEAP_END) {
        // Große Heap-Objekte enden direkt vor einer Guard-Seite. Ist die Seite
        // davor gemappt, liegt dort ein lebendes Objekt -> wir sind in seiner Guard.
        uint64_t phys;
        uint64_t page = align_down(addr, PAGE_SIZE);
        if (translate_in(read_cr3() & PTE_ADDR, page, &phys)) {
            return "Kernel-Heap: belegtes großes Objekt";
        }
        if (page > KHEAP_BASE && translate_in(read_cr3() & PTE_ADDR, page - PAGE_SIZE, &phys)) {
            return "Kernel-Heap: Guard-Seite hinter einem großen Objekt (über das Ende geschrieben?)";
        }
        return "Kernel-Heap: nicht belegt (Objekt schon mit kfree freigegeben?)";
    }
    if (addr >= KSTACKS_BASE && addr < KSTACKS_END)      return "Kernel-Stacks";
    if (addr >= 0xffffffff80000000ULL)                   return "Kernel-Image";
    return "unbenutzt";
}

/* Seitentabellen-Weg einer Adresse ausgeben — zeigt, auf welcher Stufe es endet. */
void vmm_explain(uint64_t addr) {
    if (hhdm_offset == 0) {
        return;     // so früh im Boot kennen wir die HHDM noch nicht -> Tabellen nicht lesbar
    }
    bool guard;
    const char *name = region_name(addr, &guard);
    kprintf("  Bereich: %s%s%s\n", guard ? ANSI_YELLOW "Guard-Seite von " : "", name,
            guard ? ANSI_RESET : "");

    if (addr >= 0x0000800000000000ULL && addr < 0xffff800000000000ULL) {
        return;     // nicht-kanonisch: es gibt keinen Tabellenweg
    }
    static const char *const level_names[] = { "", "PT", "PD", "PDPT", "PML4" };
    uint64_t *tbl = table(read_cr3());
    kprintf("  Tabellen:");
    for (int level = 4; level >= 1; level--) {
        unsigned i = idx(addr, level);
        uint64_t e = tbl[i];
        kprintf(" %s[%u]", level_names[level], i);
        if (!(e & PTE_PRESENT)) {
            kprintf(" = " ANSI_RED "nicht vorhanden" ANSI_RESET "\n");
            return;
        }
        bool leaf = level == 1 || (level <= 3 && (e & PTE_HUGE));
        if (leaf) {
            uint64_t size = 1ULL << (12 + 9 * (level - 1));
            kprintf(" = %p %s%s%s\n", (void *)leaf_phys(e, size),
                    (e & PTE_WRITE) ? "RW" : "R-", (e & PTE_NX) ? " NX" : " X",
                    (level == 2) ? " (2 MiB)" : (level == 3) ? " (1 GiB)" : "");
            return;
        }
        if ((e & PTE_ADDR) >= hhdm_top) {
            // Seitentabellen liegen immer in normalem RAM. Zeigt der Eintrag woandershin,
            // ist er kaputt — nicht weiterlesen, sonst gibt es mitten in der Fehlerausgabe einen Fehler.
            kprintf(" = " ANSI_RED "kaputter Eintrag %#lx" ANSI_RESET "\n", e);
            return;
        }
        kprintf(" ->");
        tbl = table(e);
    }
}

/* --- Aufbau ---------------------------------------------------------------- */

extern char kernel_start[], text_start[], rodata_start[], rodata_end[];
extern char kernel_stack_bottom[], kernel_stack_top[], data_start[], kernel_end[];

/*
 * HHDM für [base, base+len): 2-MiB-Seiten wo möglich, sonst 4 KiB.
 * Bereiche der Speicherkarte dürfen sich (außer "frei"/"Bootloader") überlappen
 * und unausgerichtet sein. Ist ein 2-MiB-Block deshalb schon teilweise mit
 * 4-KiB-Seiten belegt, mappen wir ihn eben auch in 4-KiB-Schritten; schon
 * Gemapptes wird übersprungen (das erste Mapping gewinnt).
 */
static void map_hhdm_range(uint64_t base, uint64_t len, unsigned flags) {
    uint64_t p   = align_down(base, PAGE_SIZE);
    uint64_t end = align_up(base + len, PAGE_SIZE);
    if (end > hhdm_top) {
        hhdm_top = end;
    }
    while (p < end) {
        enum map_result r = MAP_EXISTS;
        if (p % SIZE_2M == 0 && end - p >= SIZE_2M) {
            r = map_in(kernel_pml4, p + hhdm_offset, p, flags, true);
            if (r == MAP_OK) {
                p += SIZE_2M;
                continue;
            }
        }
        r = map_in(kernel_pml4, p + hhdm_offset, p, flags, false);
        if (r == MAP_NOMEM) {
            panic("vmm: kein Speicher für die HHDM-Tabellen");
        }
        p += PAGE_SIZE;
    }
}

/* Ein Kernel-Segment neu mappen: physische Adressen aus Limines Tabellen übernehmen. */
static void map_kernel_range(uint64_t limine_cr3, char *start, char *end, unsigned flags) {
    for (uint64_t v = (uint64_t)start; v < (uint64_t)end; v += PAGE_SIZE) {
        uint64_t phys;
        if (!translate_in(limine_cr3, v, &phys)) {
            panic("vmm: Kernel-Seite %p ist bei Limine nicht gemappt", (void *)v);
        }
        if (map_in(kernel_pml4, v, phys, flags, false) != MAP_OK) {
            panic("vmm: Kernel-Seite %p konnte nicht gemappt werden", (void *)v);
        }
    }
}

void *vmm_alloc_stack(size_t pages, const char *name) {
    static uint64_t next = KSTACKS_BASE;
    uint64_t guard  = next;
    uint64_t bottom = guard + PAGE_SIZE;
    uint64_t top    = bottom + pages * PAGE_SIZE;
    if (top > KSTACKS_END) {
        panic("vmm: Stack-Bereich erschöpft");
    }
    for (uint64_t v = bottom; v < top; v += PAGE_SIZE) {
        uint64_t phys = pmm_alloc_zero();
        if (phys == 0 || !vmm_map(v, phys, VMM_WRITE)) {
            panic("vmm: kein Speicher für Stack \"%s\"", name);
        }
    }
    next = top;     // der nächste Stack beginnt mit seiner eigenen Guard-Seite
    vmm_name_region(guard, bottom, name, true);
    vmm_name_region(bottom, top, name, false);
    stack_register((void *)bottom, (void *)top);
    return (void *)top;
}

void vmm_init(void) {
    uint64_t limine_cr3 = read_cr3() & PTE_ADDR;
    limine_root = limine_cr3;

    // NX: nur wenn die CPU es kann (CPUID), und dann muss es in EFER an sein —
    // sonst ist Bit 63 "reserviert" und jeder Zugriff gibt einen Page Fault.
    nx_supported = cpu_has_nx();
    if (nx_supported) {
        uint64_t efer = rdmsr(MSR_EFER);
        if (!(efer & EFER_NXE)) {
            wrmsr(MSR_EFER, efer | EFER_NXE);
        }
    }
    // Write-Combining für den Framebuffer verlässt sich auf Limines PAT-Belegung (PAT5 = WC).
    uint64_t pat = rdmsr(MSR_PAT);
    if (((pat >> 40) & 0xFF) != PAT_TYPE_WC) {
        panic("PAT-Eintrag 5 ist nicht Write-Combining (PAT = %#lx)", pat);
    }

    kernel_pml4 = pmm_alloc_zero();
    if (kernel_pml4 == 0) {
        panic("vmm: kein Speicher für die PML4");
    }

    // 1. HHDM: alles, was physisch Speicher oder Gerät ist und das wir ansprechen müssen.
    //    Zuerst der Framebuffer (Write-Combining), genau so groß, wie Limine ihn beschreibt —
    //    die FRAMEBUFFER-Einträge der Speicherkarte sind laut Spezifikation nur "illustrativ".
    struct limine_framebuffer *fb = boot_framebuffer();
    if (fb != NULL) {
        map_hhdm_range(virt_to_phys_hhdm(fb->address), fb->pitch * fb->height, VMM_WRITE | VMM_WC);
    }
    for (size_t i = 0; i < boot_memmap_count(); i++) {
        const struct mem_region *r = boot_memmap_entry(i);
        switch (r->type) {
        case LIMINE_MEMMAP_USABLE:
        case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
        case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
        case LIMINE_MEMMAP_ACPI_NVS:
        case LIMINE_MEMMAP_RESERVED_MAPPED:
            map_hhdm_range(r->base, r->length, VMM_WRITE);   // beschreibbar, aber nie ausführbar
            break;
        case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
            // Nur lesbar: sonst hätte der Kernel-Code über die HHDM eine zweite,
            // *beschreibbare* Adresse — und W^X wäre umgangen.
            map_hhdm_range(r->base, r->length, 0);
            break;
        default:
            break;      // reserviert / defekt / Framebuffer (schon oben): nicht mappen
        }
    }

    // Unser Adresslayout (mm.h) setzt voraus, dass die HHDM unterhalb des Heaps endet.
    // Limine darf die HHDM-Basis verschieben (z. B. zufällig) — also prüfen.
    if (hhdm_offset < 0xffff800000000000ULL || hhdm_offset + hhdm_top > KHEAP_BASE) {
        panic("vmm: HHDM [%p, %p) passt nicht ins Adresslayout (Heap ab %p)",
              (void *)hhdm_offset, (void *)(hhdm_offset + hhdm_top), (void *)KHEAP_BASE);
    }

    // 2. Kernel-Image, Segment für Segment mit eigenen Rechten (W^X: nie schreibbar UND ausführbar).
    map_kernel_range(limine_cr3, kernel_start, text_start, 0);                    // Requests: R
    map_kernel_range(limine_cr3, text_start, rodata_start, VMM_EXEC);             // Code: R X
    map_kernel_range(limine_cr3, rodata_start, rodata_end, 0);                    // Konstanten: R
    // [rodata_end, kernel_stack_bottom) = Guard-Seite: bleibt ungemappt
    map_kernel_range(limine_cr3, kernel_stack_bottom, kernel_stack_top, VMM_WRITE); // Stack: RW
    map_kernel_range(limine_cr3, data_start, kernel_end, VMM_WRITE);              // Daten: RW

    TRACE(TC_MEM, "Seitentabellen gebaut: PML4 bei phys %#lx, %lu x 2 MiB + %lu x 4 KiB, %lu Tabellenseiten",
          kernel_pml4, maps_2m, maps_4k, pt_pages);

    // 3. Umschalten. Ab hier gelten unsere Tabellen; Limines werden nicht mehr gebraucht.
    __asm__ volatile ("mov %0, %%cr3" : : "r"(kernel_pml4) : "memory");
    TRACE(TC_MEM, "CR3 umgeschaltet: %#lx (Limine) -> %#lx (void)", limine_cr3, kernel_pml4);

    vmm_name_region((uint64_t)rodata_end, (uint64_t)kernel_stack_bottom, "Kernel-Stack", true);
    vmm_name_region((uint64_t)kernel_stack_bottom, (uint64_t)kernel_stack_top, "Kernel-Stack", false);

    // 4. Neue IST-Stacks mit Guard-Seiten (die Boot-IST-Stacks in .bss haben keine).
    gdt_set_ist(IST_DOUBLE_FAULT,  vmm_alloc_stack(4, "IST #DF"));
    gdt_set_ist(IST_NMI,           vmm_alloc_stack(4, "IST NMI"));
    gdt_set_ist(IST_MACHINE_CHECK, vmm_alloc_stack(4, "IST #MC"));
    TRACE(TC_CPU, "IST-Stacks ersetzt: 3 x 16 KiB mit Guard-Seite ab %#lx", (uint64_t)KSTACKS_BASE);
}
