#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pci.h"

/*
 * Was virtio-blk (Etappe 14) und virtio-net (Etappe 19) gemeinsam haben: die "moderne" PCI-
 * Schnittstelle von virtio 1.x. Wo die Register liegen, steht in herstellerspezifischen PCI-
 * Capabilities (common, notify, isr, device); Aufträge reisen über Virtqueues im RAM.
 */

#define VIRTIO_VENDOR 0x1AF4

/* Arten von Register-Fenstern (Byte 3 der herstellerspezifischen Capability) */
#define VIRTIO_CFG_COMMON 1
#define VIRTIO_CFG_NOTIFY 2
#define VIRTIO_CFG_ISR    3
#define VIRTIO_CFG_DEVICE 4

/* Gemeinsame Register (common cfg) */
#define VC_DFSELECT   0x00   // device_feature_select (32)
#define VC_DF         0x04   // device_feature
#define VC_GFSELECT   0x08   // driver_feature_select
#define VC_GF         0x0C   // driver_feature
#define VC_MSIX       0x10   // config_msix_vector (16)
#define VC_NUMQ       0x12
#define VC_STATUS     0x14   // device_status (8)
#define VC_GEN        0x15   // config_generation (8)
#define VC_QSELECT    0x16   // (16)
#define VC_QSIZE      0x18
#define VC_QMSIX      0x1A
#define VC_QENABLE    0x1C
#define VC_QNOTIFYOFF 0x1E
#define VC_QDESC      0x20   // (64)
#define VC_QDRIVER    0x28   // avail-Ring
#define VC_QDEVICE    0x30   // used-Ring

/* device_status: der Treiber meldet, wie weit er ist */
#define VS_ACKNOWLEDGE 1     // "ich habe dich gesehen"
#define VS_DRIVER      2     // "und weiß, was du bist"
#define VS_DRIVER_OK   4     // "fertig eingerichtet, los"
#define VS_FEATURES_OK 8     // "mit diesen Fähigkeiten einverstanden"
#define VS_FAILED      128

#define VIRTIO_F_VERSION_1 32   // spricht virtio 1.x (Pflicht für die "moderne" Schnittstelle)
#define VIRTIO_NO_VECTOR   0xFFFF

/* Virtqueue (split): Deskriptor, avail-Ring, used-Ring */
struct vq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};
#define VQ_D_NEXT  1
#define VQ_D_WRITE 2        // das GERÄT schreibt hinein (aus Sicht des Treibers: Ergebnis)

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
#define VQ_USED_NO_NOTIFY 1     // used.flags: "du musst mich nicht anstoßen" (das Gerät sieht selbst nach)

/* Register-Fenster einer virtio-Capability: BAR + Offset, ungecacht gemappt. NULL: kaputt. */
volatile uint8_t *virtio_map_cap(struct pci_device *p, uint8_t cap, uint32_t *len_out);

/* Die vier Fenster eines Geräts suchen. false: keine moderne virtio-Schnittstelle. */
struct virtio_regs {
    volatile uint8_t *common, *notify, *isr, *cfg;
    uint32_t          notify_mult, notify_len, cfg_len;
};
bool virtio_find_regs(struct pci_device *p, struct virtio_regs *r);

/* Zurücksetzen, ACKNOWLEDGE|DRIVER, Fähigkeiten aushandeln (want & was das Gerät kann, VERSION_1 Pflicht),
   FEATURES_OK. NULL = gut, *got = ausgehandelt; sonst der Grund. */
const char *virtio_negotiate(struct virtio_regs *r, uint64_t want, uint64_t *got);

static inline void vbarrier(void) { __asm__ volatile ("" ::: "memory"); }
static inline void vmfence(void)  { __asm__ volatile ("mfence" ::: "memory"); }

static inline uint8_t  vr8(volatile uint8_t *b, uint32_t o)  { return *(volatile uint8_t *)(b + o); }
static inline uint16_t vr16(volatile uint8_t *b, uint32_t o) { return *(volatile uint16_t *)(b + o); }
static inline uint32_t vr32(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void vw8(volatile uint8_t *b, uint32_t o, uint8_t v)   { *(volatile uint8_t *)(b + o) = v; }
static inline void vw16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static inline void vw32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static inline void vw64(volatile uint8_t *b, uint32_t o, uint64_t v) {
    vw32(b, o, (uint32_t)v);            // 64-Bit-Felder: zwei 32-Bit-Zugriffe (so verlangt es die Spezifikation)
    vw32(b, o + 4, (uint32_t)(v >> 32));
}
