#include "pci.h"
#include "apic.h"
#include "cpu.h"
#include "io.h"
#include "kstring.h"
#include "mm.h"
#include "trace.h"
#include "vmm.h"

static struct pci_device devices[PCI_MAX_DEVICES];
static uint32_t ndevices;

static inline void outl(uint16_t port, uint32_t v) {
    __asm__ volatile ("outl %0, %1" : : "a"(v), "Nd"(port) : "memory");
}
static inline uint32_t inl(uint16_t port) {
    uint32_t v;
    __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

/* Adresse: Bit 31 = an, Bus 23–16, Gerät 15–11, Funktion 10–8, Register 7–2 (nur ganze 32 Bit) */
static uint32_t cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    uint64_t f = irq_save();        // Adresse und Daten sind zwei Zugriffe: niemand darf dazwischen
    outl(0xCF8, 0x80000000u | (uint32_t)bus << 16 | (uint32_t)dev << 11 | (uint32_t)fn << 8 | (off & 0xFC));
    uint32_t v = inl(0xCFC);
    irq_restore(f);
    return v;
}

static void cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v) {
    uint64_t f = irq_save();
    outl(0xCF8, 0x80000000u | (uint32_t)bus << 16 | (uint32_t)dev << 11 | (uint32_t)fn << 8 | (off & 0xFC));
    outl(0xCFC, v);
    irq_restore(f);
}

uint32_t pci_read32(const struct pci_device *d, uint8_t off) {
    return cfg_read(d->bus, d->dev, d->fn, off);
}
uint16_t pci_read16(const struct pci_device *d, uint8_t off) {
    return (uint16_t)(pci_read32(d, off) >> ((off & 2) * 8));
}
uint8_t pci_read8(const struct pci_device *d, uint8_t off) {
    return (uint8_t)(pci_read32(d, off) >> ((off & 3) * 8));
}
void pci_write32(const struct pci_device *d, uint8_t off, uint32_t v) {
    cfg_write(d->bus, d->dev, d->fn, off, v);
}
void pci_write16(const struct pci_device *d, uint8_t off, uint16_t v) {
    uint32_t old = pci_read32(d, off);
    if ((off & ~3) == 0x04) {
        old &= 0xFFFF;      // Statusregister (0x06): Bits löscht man mit einer 1 — also 0 zurückschreiben
    }
    uint32_t shift = (off & 2) * 8;
    pci_write32(d, off, (old & ~(0xFFFFu << shift)) | (uint32_t)v << shift);
}

/*
 * Größe eines BARs: alles Einsen hineinschreiben, zurücklesen — das Gerät lässt die Bits, die
 * es braucht, auf 0 (eine 16-KiB-Region hat die unteren 14 Bit fest). Danach den alten Wert
 * zurück. Währenddessen darf das Gerät keine Zugriffe sehen: Dekodieren kurz aus.
 */
static void read_bars(struct pci_device *d) {
    uint16_t cmd = pci_read16(d, 0x04);
    pci_write16(d, 0x04, cmd & ~0x3);
    for (int i = 0; i < 6; i++) {
        uint8_t off = 0x10 + i * 4;
        uint32_t lo = pci_read32(d, off);
        struct pci_bar *b = &d->bar[i];
        if (lo & 1) {                               // I/O-Ports
            pci_write32(d, off, 0xFFFFFFFF);
            uint32_t m = pci_read32(d, off) & ~0x3u;
            pci_write32(d, off, lo);
            b->io = true;
            b->base = lo & ~0x3u;
            b->size = m ? (~m + 1) & 0xFFFF : 0;
            continue;
        }
        bool is64 = ((lo >> 1) & 3) == 2;
        if (is64 && i == 5) {
            b->size = 0;    // 64-Bit-BAR im letzten Platz: es fehlt die obere Hälfte — kaputt, nicht benutzen
            continue;
        }
        uint32_t hi = is64 && i < 5 ? pci_read32(d, off + 4) : 0;
        pci_write32(d, off, 0xFFFFFFFF);
        uint64_t m = pci_read32(d, off) & ~0xFu;
        pci_write32(d, off, lo);
        if (is64 && i < 5) {
            pci_write32(d, off + 4, 0xFFFFFFFF);
            m |= (uint64_t)pci_read32(d, off + 4) << 32;
            pci_write32(d, off + 4, hi);
        } else {
            m |= 0xFFFFFFFF00000000ull;
        }
        b->base = ((uint64_t)hi << 32) | (lo & ~0xFu);
        // Alles 0 zurück: diesen BAR gibt es nicht (sonst sähe er wie 4 GiB aus)
        b->size = (m & 0xFFFFFFF0ull) || (is64 && (m >> 32)) ? ~(m & ~0xFull) + 1 : 0;
        b->is64 = is64;
        if (is64 && i < 5) {
            i++;                                    // der nächste BAR war die obere Hälfte
        }
    }
    pci_write16(d, 0x04, cmd);
}

static void add(uint8_t bus, uint8_t dev, uint8_t fn) {
    if (ndevices == PCI_MAX_DEVICES) {
        TRACE(TC_DEV, "PCI: mehr als %lu Geräte — Rest ignoriert", (uint64_t)PCI_MAX_DEVICES);
        return;
    }
    struct pci_device *d = &devices[ndevices++];
    memset(d, 0, sizeof *d);
    d->bus = bus;
    d->dev = dev;
    d->fn = fn;
    uint32_t id = pci_read32(d, 0x00), cls = pci_read32(d, 0x08);
    d->vendor = id & 0xFFFF;
    d->device = id >> 16;
    d->class_code = cls >> 24;
    d->subclass = (cls >> 16) & 0xFF;
    d->prog_if = (cls >> 8) & 0xFF;
    d->irq_pin = pci_read8(d, 0x3D);
    if ((pci_read8(d, 0x0E) & 0x7F) == 0) {         // nur normale Geräte haben 6 BARs (Brücken: 2 + Fenster)
        read_bars(d);
    }
    TRACE(TC_DEV, "PCI %02lx:%02lx.%lx  %08lx", (uint64_t)bus, (uint64_t)dev, (uint64_t)fn,
          (uint64_t)d->vendor << 16 | d->device);
}

/*
 * Alle 256 Busse × 32 Geräte durchprobieren: 8192 Lesezugriffe, ein paar Millisekunden.
 * (Eleganter wäre, den Brücken zu folgen — so übersieht man aber nichts, das die Firmware
 * ungewöhnlich verdrahtet hat.)
 */
void pci_init(void) {
    ndevices = 0;
    for (uint32_t bus = 0; bus < 256; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            if ((cfg_read(bus, dev, 0, 0) & 0xFFFF) == 0xFFFF) {
                continue;
            }
            uint8_t fns = (cfg_read(bus, dev, 0, 0x0C) >> 16) & 0x80 ? 8 : 1;   // mehrere Funktionen?
            for (uint8_t fn = 0; fn < fns; fn++) {
                if ((cfg_read(bus, dev, fn, 0) & 0xFFFF) != 0xFFFF) {
                    add(bus, dev, fn);
                }
            }
        }
    }
    TRACE(TC_DEV, "PCI: %lu Gerät(e) gefunden", (uint64_t)ndevices);
}

uint32_t pci_count(void) {
    return ndevices;
}

struct pci_device *pci_get(uint32_t i) {
    return i < ndevices ? &devices[i] : NULL;
}

const char *pci_class_name(const struct pci_device *d) {
    switch (d->class_code) {
    case 0x01:
        switch (d->subclass) {
        case 0x00: return "SCSI-Controller";
        case 0x01: return "IDE-Controller";
        case 0x06: return "SATA-Controller";
        case 0x08: return "NVMe-Controller";
        default:   return "Massenspeicher";
        }
    case 0x02: return "Netzwerk";
    case 0x03: return "Grafik";
    case 0x04: return "Multimedia";
    case 0x05: return "Speicher-Controller";
    case 0x06:
        switch (d->subclass) {
        case 0x00: return "Host-Brücke";
        case 0x01: return "ISA-Brücke";
        case 0x04: return "PCI-Brücke";
        default:   return "Brücke";
        }
    case 0x07: return "Kommunikation";
    case 0x08: return "System";
    case 0x0C:
        switch (d->subclass) {
        case 0x03: return "USB-Controller";
        case 0x05: return "SMBus";
        default:   return "serieller Bus";
        }
    default: return "sonstiges";
    }
}

uint8_t pci_find_cap(const struct pci_device *d, uint8_t id, uint8_t after) {
    if (!(pci_read16(d, 0x06) & (1 << 4))) {
        return 0;               // Statusregister: keine Capability-Liste
    }
    uint8_t off = after ? pci_read8(d, after + 1) : pci_read8(d, 0x34);
    for (int guard = 0; off >= 0x40 && guard < 48; guard++) {   // Liste könnte (kaputt) im Kreis laufen
        off &= 0xFC;
        if (pci_read8(d, off) == id) {
            return off;
        }
        off = pci_read8(d, off + 1);
    }
    return 0;
}

void pci_enable(const struct pci_device *d) {
    uint16_t cmd = pci_read16(d, 0x04);
    cmd |= (1 << 1) | (1 << 2);         // Speicherzugriff, Busmaster (DMA)
    cmd |= (1 << 10);                   // alte Interrupt-Leitung (INTx) aus: wir nehmen MSI-X
    pci_write16(d, 0x04, cmd);
}

bool pci_msix_setup(const struct pci_device *d, uint16_t entry, uint8_t vector) {
    uint8_t cap = pci_find_cap(d, PCI_CAP_MSIX, 0);
    if (cap == 0) {
        return false;
    }
    uint16_t ctl = pci_read16(d, cap + 2);
    uint32_t tsize = (ctl & 0x7FF) + 1;
    uint32_t tab = pci_read32(d, cap + 4);
    uint8_t bir = tab & 7;
    if (entry >= tsize || bir > 5 || d->bar[bir].io || d->bar[bir].base == 0) {
        return false;
    }
    uint64_t phys = d->bar[bir].base + (tab & ~7u);
    if ((uint64_t)(tab & ~7u) + tsize * 16 > d->bar[bir].size) {
        return false;       // Tabelle ragt aus dem BAR hinaus
    }
    bool cached;
    volatile uint32_t *t = vmm_map_mmio(phys, tsize * 16, &cached);
    if (t == NULL) {
        return false;
    }
    // Erst alles maskieren und einschalten, dann den einen Eintrag füllen und freigeben
    pci_write16(d, cap + 2, ctl | (1 << 15) | (1 << 14));      // an, aber ganze Funktion maskiert
    volatile uint32_t *e = t + entry * 4;
    e[3] = 1;                                   // Eintrag maskiert, solange er halb geschrieben ist
    e[0] = 0xFEE00000u | (lapic_id() << 12);    // Adresse: Local APIC dieser CPU
    e[1] = 0;
    e[2] = vector;                              // Wert: Vektor, feste Zustellung, Flanke
    e[3] = 0;                                   // frei
    pci_write16(d, cap + 2, (ctl | (1 << 15)) & ~(1 << 14));
    TRACE(TC_DEV, "MSI-X: Eintrag %lu -> Vektor %#lx (Tabelle bei %#lx, %lu Einträge)", (uint64_t)entry,
          (uint64_t)vector, phys, (uint64_t)tsize);
    return true;
}
