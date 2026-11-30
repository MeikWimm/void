#include "virtio.h"
#include "trace.h"
#include "vmm.h"

/* Gemeinsames für virtio-blk und virtio-net (virtio.h). */

volatile uint8_t *virtio_map_cap(struct pci_device *p, uint8_t cap, uint32_t *len_out) {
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

bool virtio_find_regs(struct pci_device *p, struct virtio_regs *r) {
    int guard = 0;          // eine kaputte Liste könnte im Kreis laufen
    for (uint8_t cap = pci_find_cap(p, PCI_CAP_VENDOR, 0); cap && guard < 48;
         cap = pci_find_cap(p, PCI_CAP_VENDOR, cap), guard++) {
        uint8_t type = pci_read8(p, cap + 3);
        uint32_t len = 0;
        if (type == VIRTIO_CFG_COMMON && r->common == NULL) {
            r->common = virtio_map_cap(p, cap, &len);
            if (r->common != NULL && len < 0x38) r->common = NULL;
        } else if (type == VIRTIO_CFG_NOTIFY && r->notify == NULL) {
            r->notify = virtio_map_cap(p, cap, &len);
            r->notify_mult = pci_read32(p, cap + 16);
            r->notify_len = len;
        } else if (type == VIRTIO_CFG_ISR && r->isr == NULL) {
            r->isr = virtio_map_cap(p, cap, NULL);
        } else if (type == VIRTIO_CFG_DEVICE && r->cfg == NULL) {
            r->cfg = virtio_map_cap(p, cap, &len);
            r->cfg_len = len;
        }
    }
    return r->common != NULL && r->notify != NULL && r->cfg != NULL;
}

const char *virtio_negotiate(struct virtio_regs *r, uint64_t want, uint64_t *got) {
    // 1. Zurücksetzen und warten, bis das Gerät es bestätigt
    vw8(r->common, VC_STATUS, 0);
    for (int i = 0; vr8(r->common, VC_STATUS) != 0; i++) {
        if (i > 1000000) return "Gerät lässt sich nicht zurücksetzen";
    }
    // 2. "Gesehen" und "ich bin ein Treiber dafür"
    vw8(r->common, VC_STATUS, VS_ACKNOWLEDGE);
    vw8(r->common, VC_STATUS, VS_ACKNOWLEDGE | VS_DRIVER);
    // 3. Fähigkeiten aushandeln: nur, was wir verstehen
    vw32(r->common, VC_DFSELECT, 0);
    uint64_t have = vr32(r->common, VC_DF);
    vw32(r->common, VC_DFSELECT, 1);
    have |= (uint64_t)vr32(r->common, VC_DF) << 32;
    if (!(have & (1ull << VIRTIO_F_VERSION_1))) {
        return "Gerät spricht kein virtio 1.x";
    }
    uint64_t take = have & (want | (1ull << VIRTIO_F_VERSION_1));
    vw32(r->common, VC_GFSELECT, 0);
    vw32(r->common, VC_GF, (uint32_t)take);
    vw32(r->common, VC_GFSELECT, 1);
    vw32(r->common, VC_GF, (uint32_t)(take >> 32));
    vw8(r->common, VC_STATUS, VS_ACKNOWLEDGE | VS_DRIVER | VS_FEATURES_OK);
    if (!(vr8(r->common, VC_STATUS) & VS_FEATURES_OK)) {
        return "Gerät lehnt die Fähigkeiten ab";
    }
    *got = take;
    return NULL;
}
