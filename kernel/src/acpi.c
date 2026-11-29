#include "acpi.h"
#include "boot.h"
#include "kstring.h"
#include "mm.h"
#include "panic.h"
#include "trace.h"
#include "vmm.h"

static struct acpi_info info;

struct sdt_header {
    char     signature[4];
    uint32_t length;        // ganze Tabelle inkl. Kopf
    uint8_t  revision;
    uint8_t  checksum;      // alle Bytes zusammen müssen 0 ergeben (mod 256)
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

struct rsdp {
    char     signature[8];  // "RSD PTR "
    uint8_t  checksum;      // über die ersten 20 Byte
    char     oem_id[6];
    uint8_t  revision;
    uint32_t rsdt_addr;
    // ab ACPI 2.0:
    uint32_t length;
    uint64_t xsdt_addr;
    uint8_t  ext_checksum;  // über die ganze Struktur
    uint8_t  reserved[3];
} __attribute__((packed));

static bool checksum_ok(const void *p, size_t len) {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += ((const uint8_t *)p)[i];
    }
    return sum == 0;
}

/* Tabelle über die HHDM ansprechen — aber nur, wenn sie wirklich gemappt ist. */
static const struct sdt_header *table_at(uint64_t phys) {
    uint64_t check;
    const struct sdt_header *h = phys_to_virt(phys);
    if (phys == 0 || !vmm_translate((uint64_t)h, &check)
        || !vmm_translate((uint64_t)h + sizeof *h - 1, &check)) {
        return NULL;
    }
    if (h->length < sizeof *h || !vmm_translate((uint64_t)h + h->length - 1, &check)
        || !checksum_ok(h, h->length)) {
        return NULL;
    }
    return h;
}

static void parse_madt(const struct sdt_header *h) {
    const uint8_t *p = (const uint8_t *)h;
    info.have_madt  = true;
    info.lapic_phys = *(const uint32_t *)(p + 36);
    info.has_8259   = *(const uint32_t *)(p + 40) & 1;

    // Ab Byte 44 folgen Einträge: [Typ, Länge, Daten ...]
    for (uint32_t off = 44; off + 2 <= h->length; ) {
        uint8_t type = p[off], len = p[off + 1];
        if (len < 2 || off + len > h->length) {
            break;
        }
        const uint8_t *e = p + off;
        switch (type) {
        case 0:     // Prozessor mit Local APIC
            if ((*(const uint32_t *)(e + 4) & 3) && info.ncpus < 16) {    // aktiv oder einschaltbar
                info.cpu_uids[info.ncpus] = e[2];
                info.cpu_apic_ids[info.ncpus++] = e[3];
            }
            break;
        case 1:     // I/O APIC
            if (info.nioapics < ACPI_MAX_IOAPICS) {
                struct acpi_ioapic *io = &info.ioapics[info.nioapics++];
                io->id = e[2];
                io->phys = *(const uint32_t *)(e + 4);
                io->gsi_base = *(const uint32_t *)(e + 8);
            }
            break;
        case 2:     // Interrupt Source Override
            if (info.nisos < ACPI_MAX_ISOS) {
                struct acpi_iso *iso = &info.isos[info.nisos++];
                iso->irq = e[3];
                iso->gsi = *(const uint32_t *)(e + 4);
                iso->flags = *(const uint16_t *)(e + 8);
            }
            break;
        case 4:     // Local APIC NMI: an welchem LINT-Eingang NMIs ankommen
            if (len >= 6 && info.nnmis < ACPI_MAX_NMIS) {
                struct acpi_lapic_nmi *n = &info.nmis[info.nnmis++];
                n->uid = e[2];
                n->flags = (uint16_t)(e[3] | e[4] << 8);
                n->lint = e[5] & 1;
            }
            break;
        case 5:     // 64-Bit-Adresse des Local APIC (ersetzt die 32-Bit-Angabe)
            info.lapic_phys = *(const uint64_t *)(e + 4);
            break;
        }
        off += len;
    }
}

void acpi_init(void) {
    uint64_t v = boot_rsdp();
    if (v == 0) {
        TRACE(TC_BOOT, "ACPI: keine RSDP von Limine");
        return;
    }
    const struct rsdp *r = (const struct rsdp *)v;
    if (memcmp(r->signature, "RSD PTR ", 8) != 0 || !checksum_ok(r, 20)) {
        TRACE(TC_BOOT, "ACPI: RSDP bei %#lx ist ungültig", v);
        return;
    }
    info.present = true;
    info.revision = r->revision;
    info.rsdp_phys = virt_to_phys_hhdm(r);
    memcpy(info.oem, r->oem_id, 6);
    info.oem[6] = '\0';

    // XSDT (64-Bit-Zeiger) bevorzugen, RSDT (32-Bit-Zeiger) nur bei ACPI 1.0
    bool x = r->revision >= 2 && r->xsdt_addr != 0;
    const struct sdt_header *root = table_at(x ? r->xsdt_addr : r->rsdt_addr);
    if (root == NULL) {
        TRACE(TC_BOOT, "ACPI: Wurzeltabelle nicht lesbar");
        return;
    }
    size_t entry_size = x ? 8 : 4;
    size_t n = (root->length - sizeof *root) / entry_size;
    const uint8_t *entries = (const uint8_t *)root + sizeof *root;
    for (size_t i = 0; i < n; i++) {
        uint64_t phys = x ? *(const uint64_t *)(entries + i * 8) : *(const uint32_t *)(entries + i * 4);
        const struct sdt_header *h = table_at(phys);
        if (h == NULL) {
            continue;
        }
        if (info.ntables < ACPI_MAX_TABLES) {
            memcpy(info.tables[info.ntables], h->signature, 4);
            info.tables[info.ntables][4] = '\0';
            info.ntables++;
        }
        if (memcmp(h->signature, "APIC", 4) == 0) {
            parse_madt(h);
        }
    }
    TRACE(TC_BOOT, "ACPI %lu: %lu Tabellen, RSDP bei phys %#lx", (uint64_t)info.revision,
          (uint64_t)info.ntables, info.rsdp_phys);
    if (info.have_madt) {
        TRACE(TC_INT, "MADT: %lu CPU(s), %lu I/O APIC(s), %lu Overrides, Local APIC bei %#lx",
              (uint64_t)info.ncpus, (uint64_t)info.nioapics, (uint64_t)info.nisos, info.lapic_phys);
    }
}

const struct acpi_info *acpi_info(void) {
    return &info;
}

uint32_t acpi_isa_to_gsi(uint8_t irq, uint16_t *flags) {
    for (int i = 0; i < info.nisos; i++) {
        if (info.isos[i].irq == irq) {
            *flags = info.isos[i].flags;
            return info.isos[i].gsi;
        }
    }
    *flags = 0;     // Standard für ISA: flankengesteuert, aktiv-high
    return irq;
}
