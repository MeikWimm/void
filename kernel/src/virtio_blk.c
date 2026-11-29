#include "blk.h"
#include "apic.h"
#include "cpu.h"
#include "idt.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "pmm.h"
#include "trace.h"
#include "vmm.h"

/* ===== Aufbau, wie ihn die virtio-Spezifikation 1.x vorgibt ================= */

#define VIRTIO_VENDOR       0x1AF4
#define VIRTIO_BLK_LEGACY   0x1001      // "transitional": kann alt und neu
#define VIRTIO_BLK_MODERN   0x1042      // 0x1040 + Gerätetyp 2 (Block)

/* Wo welche Register liegen, steht in herstellerspezifischen PCI-Capabilities */
#define CFG_COMMON  1
#define CFG_NOTIFY  2
#define CFG_ISR     3
#define CFG_DEVICE  4

/* Gemeinsame Register (common cfg) */
#define C_DFSELECT   0x00   // device_feature_select (32)
#define C_DF         0x04   // device_feature
#define C_GFSELECT   0x08   // driver_feature_select
#define C_GF         0x0C   // driver_feature
#define C_MSIX       0x10   // config_msix_vector (16)
#define C_NUMQ       0x12
#define C_STATUS     0x14   // device_status (8)
#define C_GEN        0x15   // config_generation (8)
#define C_QSELECT    0x16   // (16)
#define C_QSIZE      0x18
#define C_QMSIX      0x1A
#define C_QENABLE    0x1C
#define C_QNOTIFYOFF 0x1E
#define C_QDESC      0x20   // (64)
#define C_QDRIVER    0x28   // avail-Ring
#define C_QDEVICE    0x30   // used-Ring

/* device_status: der Treiber meldet, wie weit er ist */
#define S_ACKNOWLEDGE 1     // "ich habe dich gesehen"
#define S_DRIVER      2     // "und weiß, was du bist"
#define S_DRIVER_OK   4     // "fertig eingerichtet, los"
#define S_FEATURES_OK 8     // "mit diesen Fähigkeiten einverstanden"
#define S_FAILED      128

/* Fähigkeiten (Feature-Bits) */
#define F_BLK_RO      5     // Platte ist schreibgeschützt
#define F_BLK_FLUSH   9     // kann den Schreibcache leeren
#define F_VERSION_1   32    // spricht virtio 1.x (Pflicht für die "moderne" Schnittstelle)

#define NO_VECTOR     0xFFFF

/* Virtqueue (split): Deskriptor, avail-Ring, used-Ring */
struct vq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};
#define D_NEXT  1
#define D_WRITE 2           // das GERÄT schreibt hinein (aus Sicht des Treibers: Ergebnis)

struct vq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
};

struct vq_used_elem {
    uint32_t id;
    uint32_t len;
};
struct vq_used {
    uint16_t flags;
    uint16_t idx;
    struct vq_used_elem ring[];
};

/* Kopf eines Block-Auftrags */
struct blk_req {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};
#define T_IN    0           // lesen
#define T_OUT   1           // schreiben
#define T_FLUSH 4

#define QSIZE   32          // Einträge der Virtqueue (Zweierpotenz); 3 je Platz

/* Alles für die Virtqueue in EINER physischen Seite (DMA braucht physische Adressen):
     0  Deskriptoren (32 × 16)    512  avail (4 + 32 × 2)    1024  used (4 + 32 × 8)
  2048  Auftragsköpfe (8 × 16)   2304  Statusbytes (8)                              */
#define OFF_DESC   0
#define OFF_AVAIL  512
#define OFF_USED   1024
#define OFF_HDR    2048
#define OFF_STATUS 2304

enum slot_state { SLOT_FREE = 0, SLOT_BUSY, SLOT_DONE };

struct blk_slot {
    volatile uint8_t state;
    bool     orphan;            // Besitzer weg: beim Eintreffen gleich freigeben
    bool     write;
    uint32_t n;
    void    *owner;
    uint8_t *buf;               // 4 KiB, physisch zusammenhängend (eine Seite)
    uint64_t buf_phys;
};

struct blk_dev {
    struct pci_device *pci;
    volatile uint8_t  *common, *notify, *isr, *cfg;
    uint32_t           notify_mult, notify_len;
    uint16_t           qsize, notify_off;
    uint8_t           *ring;            // die eine Seite von oben
    uint64_t           ring_phys;
    struct vq_desc    *desc;
    struct vq_avail   *avail;
    struct vq_used    *used;
    struct blk_req    *hdr;
    volatile uint8_t  *status;
    uint16_t           last_used;       // bis hierher haben wir den used-Ring gelesen
    uint64_t           sectors;
    uint64_t           features;
    bool               readonly, flush, msix;
    uint8_t            vector;
    struct blk_slot    slots[BLK_SLOTS];
    struct blk_stats   stats;
    // Wer auf einen freien Platz wartet, in der Reihenfolge des Ankommens — sonst könnte einer
    // immer wieder leer ausgehen, weil ein anderer im selben Durchlauf schneller war
    void              *waiters[BLK_WAITERS];
    uint32_t           nwaiters;
};

static struct blk_dev devs[BLK_MAX];
static uint32_t ndevs;
static const char *init_error;

/* Der letzte Platz gehört dem Kernel (blk_rw_sync): sonst könnten sieben Tasks mit fertigen, noch nicht
   abgeholten Aufträgen alle Plätze halten, während der Kernel aktiv wartet — und sie kämen nie dran. */
#define KERNEL_SLOT (BLK_SLOTS - 1)
#define KERNEL_OWNER ((void *)&devs)



#define VEC_DISK_BASE 0x58      // ein Vektor pro Platte (0x50 benutzt der Selbsttest intpanic)

static inline void barrier(void) { __asm__ volatile ("" ::: "memory"); }
static inline void mfence(void)  { __asm__ volatile ("mfence" ::: "memory"); }

static inline uint8_t  r8(volatile uint8_t *b, uint32_t o)  { return *(volatile uint8_t *)(b + o); }
static inline uint16_t r16(volatile uint8_t *b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
static inline uint32_t r32(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void w8(volatile uint8_t *b, uint32_t o, uint8_t v)   { *(volatile uint8_t *)(b + o) = v; }
static inline void w16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static inline void w32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static inline void w64(volatile uint8_t *b, uint32_t o, uint64_t v) {
    w32(b, o, (uint32_t)v);             // 64-Bit-Felder: zwei 32-Bit-Zugriffe (so verlangt es die Spezifikation)
    w32(b, o + 4, (uint32_t)(v >> 32));
}

/* ===== Einrichten ============================================================ */

/* Register-Fenster aus einer virtio-Capability: BAR + Offset, ungecacht gemappt */
static volatile uint8_t *map_cap(struct pci_device *p, uint8_t cap, uint32_t *len_out) {
    uint8_t bar = pci_read8(p, cap + 4);
    uint32_t off = pci_read32(p, cap + 8), len = pci_read32(p, cap + 12);
    if (bar > 5 || p->bar[bar].io || p->bar[bar].base == 0 || len == 0 ||
        (uint64_t)off + len > p->bar[bar].size) {
        return NULL;
    }
    bool cached;
    volatile uint8_t *v = vmm_map_mmio(p->bar[bar].base + off, len, &cached);
    if (v != NULL && cached) {
        TRACE(TC_DEV, "Warnung: virtio-Register bei %#lx sind gecacht gemappt", p->bar[bar].base + off);
    }
    if (len_out) {
        *len_out = len;
    }
    return v;
}

static void blk_irq(struct interrupt_frame *f) {
    uint32_t i = (uint32_t)(f->vector - VEC_DISK_BASE);
    if (i < ndevs) {
        devs[i].stats.irqs++;
        blk_poll(&devs[i]);     // nur Plätze als fertig markieren — wecken tut der Scheduler
    }
}

static const char *setup(struct blk_dev *d, struct pci_device *p) {
    d->pci = p;
    // Die Register-Fenster suchen
    int guard = 0;          // eine kaputte Liste könnte im Kreis laufen
    for (uint8_t cap = pci_find_cap(p, PCI_CAP_VENDOR, 0); cap && guard < 48;
         cap = pci_find_cap(p, PCI_CAP_VENDOR, cap), guard++) {
        uint8_t type = pci_read8(p, cap + 3);
        uint32_t len = 0;
        if (type == CFG_COMMON && d->common == NULL) {
            d->common = map_cap(p, cap, &len);
            if (d->common != NULL && len < 0x38) d->common = NULL;
        } else if (type == CFG_NOTIFY && d->notify == NULL) {
            d->notify = map_cap(p, cap, &len);
            d->notify_mult = pci_read32(p, cap + 16);
            d->notify_len = len;
        } else if (type == CFG_ISR && d->isr == NULL) {
            d->isr = map_cap(p, cap, NULL);
        } else if (type == CFG_DEVICE && d->cfg == NULL) {
            d->cfg = map_cap(p, cap, &len);
            if (d->cfg != NULL && len < 8) d->cfg = NULL;
        }
    }
    if (d->common == NULL || d->notify == NULL || d->cfg == NULL) {
        return "keine moderne virtio-Schnittstelle (Register-Capabilities fehlen)";
    }
    pci_enable(p);

    // 1. Zurücksetzen und warten, bis das Gerät es bestätigt
    w8(d->common, C_STATUS, 0);
    for (int i = 0; r8(d->common, C_STATUS) != 0; i++) {
        if (i > 1000000) return "Gerät lässt sich nicht zurücksetzen";
    }
    // 2. "Gesehen" und "ich bin ein Treiber dafür"
    w8(d->common, C_STATUS, S_ACKNOWLEDGE);
    w8(d->common, C_STATUS, S_ACKNOWLEDGE | S_DRIVER);
    // 3. Fähigkeiten aushandeln: nur, was wir verstehen
    w32(d->common, C_DFSELECT, 0);
    uint64_t have = r32(d->common, C_DF);
    w32(d->common, C_DFSELECT, 1);
    have |= (uint64_t)r32(d->common, C_DF) << 32;
    if (!(have & (1ull << F_VERSION_1))) {
        return "Gerät spricht kein virtio 1.x";
    }
    uint64_t want = have & ((1ull << F_VERSION_1) | (1ull << F_BLK_RO) | (1ull << F_BLK_FLUSH));
    w32(d->common, C_GFSELECT, 0);
    w32(d->common, C_GF, (uint32_t)want);
    w32(d->common, C_GFSELECT, 1);
    w32(d->common, C_GF, (uint32_t)(want >> 32));
    w8(d->common, C_STATUS, S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK);
    if (!(r8(d->common, C_STATUS) & S_FEATURES_OK)) {
        return "Gerät lehnt die Fähigkeiten ab";
    }
    d->features = want;
    d->readonly = want & (1ull << F_BLK_RO);
    d->flush = want & (1ull << F_BLK_FLUSH);

    // 4. Virtqueue 0 einrichten
    w16(d->common, C_QSELECT, 0);
    uint16_t max = r16(d->common, C_QSIZE);
    if (max == 0) {
        return "Gerät hat keine Warteschlange 0";
    }
    d->qsize = max < QSIZE ? max : QSIZE;
    if (d->qsize < 3 * BLK_SLOTS || (d->qsize & (d->qsize - 1)) != 0) {     // 3 Deskriptoren je Platz
        return "Warteschlange zu klein (weniger als 24 Einträge)";
    }
    w16(d->common, C_QSIZE, d->qsize);
    d->ring_phys = pmm_alloc_zero();
    if (d->ring_phys == 0) {
        return "kein Speicher für die Warteschlange";
    }
    d->ring = phys_to_virt(d->ring_phys);
    d->desc = (struct vq_desc *)(d->ring + OFF_DESC);
    d->avail = (struct vq_avail *)(d->ring + OFF_AVAIL);
    d->used = (struct vq_used *)(d->ring + OFF_USED);
    d->hdr = (struct blk_req *)(d->ring + OFF_HDR);
    d->status = d->ring + OFF_STATUS;
    d->avail->flags = 0;            // ja, bitte Interrupts
    for (uint32_t s = 0; s < BLK_SLOTS; s++) {
        struct blk_slot *sl = &d->slots[s];
        sl->buf_phys = pmm_alloc_zero();
        if (sl->buf_phys == 0) {
            return "kein Speicher für die Puffer";
        }
        sl->buf = phys_to_virt(sl->buf_phys);
        // Feste Kette je Platz: Kopf -> Daten -> Status
        struct vq_desc *k = &d->desc[3 * s];
        k[0] = (struct vq_desc){ d->ring_phys + OFF_HDR + s * sizeof(struct blk_req), sizeof(struct blk_req),
                                 D_NEXT, (uint16_t)(3 * s + 1) };
        k[1] = (struct vq_desc){ sl->buf_phys, BLK_SECTOR, D_NEXT, (uint16_t)(3 * s + 2) };
        k[2] = (struct vq_desc){ d->ring_phys + OFF_STATUS + s, 1, D_WRITE, 0 };
    }
    w64(d->common, C_QDESC, d->ring_phys + OFF_DESC);
    w64(d->common, C_QDRIVER, d->ring_phys + OFF_AVAIL);
    w64(d->common, C_QDEVICE, d->ring_phys + OFF_USED);
    d->notify_off = r16(d->common, C_QNOTIFYOFF);
    if ((uint64_t)d->notify_off * d->notify_mult + 2 > d->notify_len) {
        return "Notify-Register liegt außerhalb seines Fensters";
    }

    // 5. Interrupt: MSI-X Eintrag 0 -> unser Vektor; das Gerät muss den Eintrag annehmen
    d->vector = (uint8_t)(VEC_DISK_BASE + (d - devs));
    w16(d->common, C_MSIX, NO_VECTOR);          // Konfigurationsänderungen: kein Interrupt
    if (pci_msix_setup(p, 0, d->vector)) {
        idt_set_handler(d->vector, blk_irq);
        w16(d->common, C_QMSIX, 0);
        d->msix = r16(d->common, C_QMSIX) == 0;
    }
    if (!d->msix) {
        w16(d->common, C_QMSIX, NO_VECTOR);
        TRACE(TC_DEV, "virtio-blk: kein MSI-X — der Scheduler fragt den used-Ring ab");
    }
    w16(d->common, C_QENABLE, 1);

    // 6. Größe lesen — zweimal, falls sie sich dazwischen ändert (config_generation)
    uint8_t g;
    do {
        g = r8(d->common, C_GEN);
        d->sectors = r32(d->cfg, 0) | (uint64_t)r32(d->cfg, 4) << 32;
    } while (g != r8(d->common, C_GEN));

    // 7. Los
    w8(d->common, C_STATUS, S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
    TRACE(TC_DEV, "virtio-blk: %lu Sektoren, Warteschlange %lu, %lu Plätze, Notify-Offset %lu",
          d->sectors, (uint64_t)d->qsize, (uint64_t)BLK_SLOTS, (uint64_t)d->notify_off * d->notify_mult);
    return NULL;
}

void blk_init(void) {
    for (uint32_t i = 0; i < pci_count() && ndevs < BLK_MAX; i++) {
        struct pci_device *p = pci_get(i);
        if (p->vendor != VIRTIO_VENDOR || (p->device != VIRTIO_BLK_MODERN && p->device != VIRTIO_BLK_LEGACY)) {
            continue;
        }
        struct blk_dev *d = &devs[ndevs];
        memset(d, 0, sizeof *d);
        const char *err = setup(d, p);
        if (err != NULL) {
            if (d->common != NULL) {
                w8(d->common, C_STATUS, S_FAILED);
            }
            pci_write16(p, 0x04, pci_read16(p, 0x04) & ~(1 << 2));  // kein DMA mehr (Seiten bleiben liegen)
            init_error = err;
            TRACE(TC_DEV, "virtio-blk %02lx:%02lx.%lx nicht in Betrieb", (uint64_t)p->bus, (uint64_t)p->dev,
                  (uint64_t)p->fn);
            continue;               // (der Platz in devs wird für das nächste Gerät wiederverwendet)
        }
        p->driver = "virtio-blk";
        ndevs++;
    }
}

uint32_t blk_count(void)                         { return ndevs; }
struct blk_dev *blk_get(uint32_t i)              { return i < ndevs ? &devs[i] : NULL; }
uint64_t blk_sectors(const struct blk_dev *d)    { return d->sectors; }
bool blk_readonly(const struct blk_dev *d)       { return d->readonly; }
bool blk_has_flush(const struct blk_dev *d)      { return d->flush; }
bool blk_uses_msix(const struct blk_dev *d)      { return d->msix; }
const struct pci_device *blk_pci(const struct blk_dev *d) { return d->pci; }
const struct blk_stats *blk_stats(const struct blk_dev *d) { return &d->stats; }
const char *blk_init_error(void)                 { return init_error; }
uint32_t blk_queue_size(const struct blk_dev *d) { return d->qsize; }

/* ===== Aufträge ============================================================== */

/* Fertige Ketten aus dem used-Ring holen. Läuft im Interrupt UND bei Abfragen — daher mit cli. */
void blk_poll(struct blk_dev *d) {
    uint64_t f = irq_save();
    for (;;) {
        uint16_t idx = *(volatile uint16_t *)&d->used->idx;
        if (idx == d->last_used) {
            break;
        }
        barrier();      // erst idx lesen, dann den Eintrag (x86 ordnet Lesezugriffe, der Compiler nicht)
        uint32_t id = d->used->ring[d->last_used % d->qsize].id;
        d->last_used++;
        uint32_t s = id / 3;
        if (id % 3 != 0 || s >= BLK_SLOTS || d->slots[s].state != SLOT_BUSY) {
            TRACE(TC_DEV, "virtio-blk: unerwartete Kette %lu im used-Ring", (uint64_t)id);
            continue;
        }
        struct blk_slot *sl = &d->slots[s];
        d->stats.completions++;
        if (d->status[s] != 0) {
            d->stats.errors++;
        }
        if (sl->orphan) {
            sl->orphan = false;
            sl->owner = NULL;
            sl->state = SLOT_FREE;
        } else {
            sl->state = SLOT_DONE;
        }
    }
    irq_restore(f);
}

static int waiter_pos(const struct blk_dev *d, const void *owner) {
    for (uint32_t i = 0; i < d->nwaiters; i++) {
        if (d->waiters[i] == owner) {
            return (int)i;
        }
    }
    return -1;
}

static void waiter_remove(struct blk_dev *d, uint32_t i) {
    for (; i + 1 < d->nwaiters; i++) {
        d->waiters[i] = d->waiters[i + 1];
    }
    d->nwaiters--;
}

/* Darf owner jetzt einen Auftrag abschicken? Ein Platz frei und niemand wartet schon länger. */
bool blk_slot_available(struct blk_dev *d, const void *owner) {
    blk_poll(d);
    if (d->nwaiters > 0 && d->waiters[0] != owner) {
        return false;
    }
    for (uint32_t s = 0; s < KERNEL_SLOT; s++) {
        if (d->slots[s].state == SLOT_FREE) {
            return true;
        }
    }
    return false;
}

static int submit(struct blk_dev *d, uint32_t type, uint64_t sector, uint32_t n, const void *data, void *owner) {
    uint64_t f = irq_save();
    int s = -1;
    uint32_t busy = 0;
    for (uint32_t i = 0; i < BLK_SLOTS; i++) {
        bool mine = (owner == KERNEL_OWNER) == (i == KERNEL_SLOT);
        if (d->slots[i].state == SLOT_FREE && s < 0 && mine) {
            s = (int)i;
        } else if (d->slots[i].state != SLOT_FREE && d->slots[i].buf != NULL) {
            busy++;
        }
    }
    if (s < 0) {
        irq_restore(f);
        return -1;
    }
    struct blk_slot *sl = &d->slots[s];
    sl->state = SLOT_BUSY;
    sl->orphan = false;
    sl->owner = owner;
    sl->write = type == T_OUT;
    sl->n = n;
    if (busy + 1 > d->stats.max_inflight) {
        d->stats.max_inflight = busy + 1;
    }
    if (type == T_OUT && data != NULL) {
        memcpy(sl->buf, data, (size_t)n * BLK_SECTOR);
    }
    d->hdr[s] = (struct blk_req){ type, 0, sector };
    d->status[s] = 0xFF;                            // das Gerät überschreibt es (0 = ok)
    struct vq_desc *k = &d->desc[3 * s];
    if (type == T_FLUSH) {
        k[0].next = (uint16_t)(3 * s + 2);          // ohne Daten: Kopf -> Status
    } else {
        k[0].next = (uint16_t)(3 * s + 1);
        k[1].len = n * BLK_SECTOR;
        k[1].flags = D_NEXT | (type == T_IN ? D_WRITE : 0);     // lesen: das Gerät schreibt in den Puffer
    }
    // In den avail-Ring stellen, ERST DANN idx erhöhen: das Gerät darf nie einen halben Eintrag sehen
    d->avail->ring[d->avail->idx % d->qsize] = (uint16_t)(3 * s);
    barrier();
    *(volatile uint16_t *)&d->avail->idx = d->avail->idx + 1;
    mfence();                                       // idx muss im RAM stehen, bevor das Gerät nachsieht
    w16(d->notify, (uint32_t)d->notify_off * d->notify_mult, 0);     // "Warteschlange 0 hat Neues"
    if (type == T_IN) {
        d->stats.reads++;
        d->stats.sectors_read += n;
    } else if (type == T_OUT) {
        d->stats.writes++;
        d->stats.sectors_written += n;
    } else {
        d->stats.flushes++;
    }
    irq_restore(f);
    return s;
}

int blk_submit(struct blk_dev *d, bool write, uint64_t sector, uint32_t n, const void *data, void *owner) {
    if (n == 0 || n > BLK_SLOT_SECTORS || sector >= d->sectors || n > d->sectors - sector) {
        return -1;
    }
    uint64_t f = irq_save();
    int pos = waiter_pos(d, owner);
    int s = -1;
    if (d->nwaiters == 0 || pos == 0) {         // erst, wer schon länger wartet
        s = submit(d, write ? T_OUT : T_IN, sector, n, data, owner);
    }
    if (s >= 0 && pos == 0) {
        waiter_remove(d, 0);
    } else if (s < 0 && pos < 0 && d->nwaiters < BLK_WAITERS) {
        d->waiters[d->nwaiters++] = owner;      // hinten anstellen
        d->stats.slot_waits++;
    }
    irq_restore(f);
    return s;
}

bool blk_done(struct blk_dev *d, int slot) {
    if (slot < 0 || slot >= BLK_SLOTS) {
        return false;
    }
    if (d->slots[slot].state == SLOT_BUSY) {
        blk_poll(d);
    }
    return d->slots[slot].state == SLOT_DONE;
}

bool blk_finish(struct blk_dev *d, int slot, void *out, uint32_t n) {
    struct blk_slot *sl = &d->slots[slot];
    bool ok = d->status[slot] == 0;
    if (ok && !sl->write && out != NULL) {
        memcpy(out, sl->buf, (size_t)(n < sl->n ? n : sl->n) * BLK_SECTOR);
    }
    uint64_t f = irq_save();
    sl->owner = NULL;
    sl->state = SLOT_FREE;
    irq_restore(f);
    return ok;
}

void blk_forget(void *owner) {
    if (owner == NULL) {
        return;
    }
    uint64_t f = irq_save();
    for (uint32_t i = 0; i < ndevs; i++) {
        int pos = waiter_pos(&devs[i], owner);
        if (pos >= 0) {
            waiter_remove(&devs[i], (uint32_t)pos);     // wartet nicht mehr: der Nächste ist dran
        }
        for (uint32_t s = 0; s < BLK_SLOTS; s++) {
            struct blk_slot *sl = &devs[i].slots[s];
            if (sl->owner != owner || sl->buf == NULL) {
                continue;
            }
            if (sl->state == SLOT_DONE) {
                sl->owner = NULL;
                sl->state = SLOT_FREE;
            } else if (sl->state == SLOT_BUSY) {
                sl->orphan = true;      // das Gerät schreibt noch in den Puffer: erst danach frei
                sl->owner = NULL;
            }
        }
    }
    irq_restore(f);
}

/* ===== Synchron ============================================================== */

static bool wait_sync(struct blk_dev *d, int s) {
    while (!blk_done(d, s)) {
        __asm__ volatile ("pause");
    }
    return true;
}

static int submit_sync(struct blk_dev *d, uint32_t type, uint64_t sector, uint32_t n, const void *data) {
    int s;
    while ((s = submit(d, type, sector, n, data, KERNEL_OWNER)) < 0) {
        blk_poll(d);        // alle Plätze belegt (Programme): warten, bis einer frei wird
        __asm__ volatile ("pause");
    }
    return s;
}

bool blk_rw_sync(struct blk_dev *d, bool write, uint64_t sector, uint32_t n, void *buf) {
    uint8_t *p = buf;
    if (sector >= d->sectors || n > d->sectors - sector) {
        return false;
    }
    while (n > 0) {
        uint32_t k = n < BLK_SLOT_SECTORS ? n : BLK_SLOT_SECTORS;
        int s = submit_sync(d, write ? T_OUT : T_IN, sector, k, p);
        wait_sync(d, s);
        if (!blk_finish(d, s, p, k)) {
            return false;
        }
        p += (size_t)k * BLK_SECTOR;
        sector += k;
        n -= k;
    }
    return true;
}

bool blk_flush_sync(struct blk_dev *d) {
    if (!d->flush) {
        return true;        // ohne Schreibcache gibt es nichts zu leeren
    }
    int s = submit_sync(d, T_FLUSH, 0, 0, NULL);
    wait_sync(d, s);
    return blk_finish(d, s, NULL, 0);
}
