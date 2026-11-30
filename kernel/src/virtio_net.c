#include "net.h"
#include "cpu.h"
#include "idt.h"
#include "kstring.h"
#include "mm.h"
#include "pmm.h"
#include "trace.h"
#include "virtio.h"

/* virtio-net (net.h): Treiber für die erste Netzkarte. */

#define VIRTIO_NET_LEGACY 0x1000        // "transitional": kann alt und neu
#define VIRTIO_NET_MODERN 0x1041        // 0x1040 + Gerätetyp 1 (Netz)

#define F_NET_MAC 5                     // das Gerät nennt seine MAC-Adresse (im Geräte-Fenster, Byte 0-5)

#define HDR  12                         // virtio_net_hdr (mit num_buffers — bei virtio 1.x immer dabei)
#define BUF  2048                       // ein Puffer: Kopf + größter Rahmen passt hinein (2 pro Seite)
#define QMAX 32                         // größte Virtqueue, die wir anlegen

/* Eine Virtqueue in EINER Seite:  0 Deskriptoren (32 × 16)   512 avail (4 + 32 × 2 + 2)   1024 used (4 + 32 × 8 + 2) */
#define OFF_DESC  0
#define OFF_AVAIL 512
#define OFF_USED  1024

#define VEC_NET 0x5C                    // (0x58..0x5B: die Platten)

struct queue {
    uint16_t         index;             // 0 Empfang, 1 Senden
    uint16_t         size;
    uint16_t         last_used;         // bis hierher haben wir den used-Ring gelesen
    uint16_t         notify_off;
    uint64_t         phys;
    struct vq_desc  *desc;
    struct vq_avail *avail;
    struct vq_used  *used;
    uint8_t         *buf[QMAX];         // Puffer i gehört zu Deskriptor i, für immer
    uint64_t         buf_phys[QMAX];
};

static struct {
    bool               present, msix;
    struct pci_device *pci;
    struct virtio_regs r;
    struct queue       rx, tx;
    bool               tx_busy[QMAX];
    uint32_t           tx_inflight;
    uint8_t            mac[6];
    struct net_stats   st;
} nd;

static const char *init_error;

static void kick(struct queue *q) {
    if (q->used->flags & VQ_USED_NO_NOTIFY) {
        return;                         // das Gerät sieht gerade selbst nach
    }
    nd.st.kicks++;
    vw16(nd.r.notify, (uint32_t)q->notify_off * nd.r.notify_mult, q->index);
}

/* Deskriptor id (wieder) in den avail-Ring stellen. ERST den Eintrag, DANN idx: das Gerät darf nie
   einen halben Eintrag sehen. */
static void offer(struct queue *q, uint16_t id) {
    q->avail->ring[q->avail->idx % q->size] = id;
    vbarrier();
    *(volatile uint16_t *)&q->avail->idx = q->avail->idx + 1;
    vmfence();                          // idx muss im RAM stehen, bevor das Gerät nachsieht
}

static void net_irq(struct interrupt_frame *f) {
    (void)f;
    nd.st.irqs++;       // mehr nicht: abgeholt wird in net_recv, gemeldet vom Scheduler (nic_tick)
}

static const char *setup_queue(struct queue *q, uint16_t index, uint16_t want, bool device_writes) {
    q->index = index;
    vw16(nd.r.common, VC_QSELECT, index);
    uint16_t max = vr16(nd.r.common, VC_QSIZE);
    if (max == 0) {
        return "Gerät hat zu wenige Warteschlangen";
    }
    q->size = max < want ? max : want;
    if (q->size < 4 || (q->size & (q->size - 1)) != 0) {
        return "Warteschlange zu klein oder keine Zweierpotenz";
    }
    vw16(nd.r.common, VC_QSIZE, q->size);
    q->phys = pmm_alloc_zero();
    if (q->phys == 0) {
        return "kein Speicher für die Warteschlange";
    }
    uint8_t *page = phys_to_virt(q->phys);
    q->desc = (struct vq_desc *)(page + OFF_DESC);
    q->avail = (struct vq_avail *)(page + OFF_AVAIL);
    q->used = (struct vq_used *)(page + OFF_USED);
    q->avail->flags = 0;                // ja, bitte Interrupts
    for (uint16_t i = 0; i < q->size; i += 2) {
        uint64_t p = pmm_alloc_zero();
        if (p == 0) {
            return "kein Speicher für die Puffer";
        }
        for (uint16_t k = 0; k < 2 && i + k < q->size; k++) {
            q->buf_phys[i + k] = p + k * BUF;
            q->buf[i + k] = (uint8_t *)phys_to_virt(p) + k * BUF;
            // Ein Deskriptor pro Puffer, ohne Kette: Kopf und Rahmen liegen hintereinander (virtio 1.x
            // erlaubt jede Aufteilung). Empfangen: das Gerät schreibt hinein.
            q->desc[i + k] = (struct vq_desc){ q->buf_phys[i + k], BUF, device_writes ? VQ_D_WRITE : 0, 0 };
        }
    }
    vw64(nd.r.common, VC_QDESC, q->phys + OFF_DESC);
    vw64(nd.r.common, VC_QDRIVER, q->phys + OFF_AVAIL);
    vw64(nd.r.common, VC_QDEVICE, q->phys + OFF_USED);
    q->notify_off = vr16(nd.r.common, VC_QNOTIFYOFF);
    if ((uint64_t)q->notify_off * nd.r.notify_mult + 2 > nd.r.notify_len) {
        return "Notify-Register liegt außerhalb seines Fensters";
    }
    if (nd.msix) {
        vw16(nd.r.common, VC_QMSIX, 0);             // beide Warteschlangen auf Eintrag 0
        if (vr16(nd.r.common, VC_QMSIX) != 0) {
            nd.msix = false;                        // nimmt es nicht an: dann eben abfragen (wie virtio-blk)
        }
    }
    if (!nd.msix) {
        vw16(nd.r.common, VC_QMSIX, VIRTIO_NO_VECTOR);
    }
    vw16(nd.r.common, VC_QENABLE, 1);
    return NULL;
}

static const char *setup(struct pci_device *p) {
    nd.pci = p;
    if (!virtio_find_regs(p, &nd.r)) {
        return "keine moderne virtio-Schnittstelle (Register-Capabilities fehlen)";
    }
    pci_enable(p);
    uint64_t got = 0;
    const char *err = virtio_negotiate(&nd.r, 1ull << F_NET_MAC, &got);
    if (err != NULL) {
        return err;
    }
    // Interrupt: MSI-X Eintrag 0 -> unser Vektor (beide Warteschlangen). Ohne: der Scheduler fragt ab.
    vw16(nd.r.common, VC_MSIX, VIRTIO_NO_VECTOR);   // Konfigurationsänderungen: kein Interrupt
    if (pci_msix_setup(p, 0, VEC_NET)) {
        idt_set_handler(VEC_NET, net_irq);
        nd.msix = true;
    }
    if ((err = setup_queue(&nd.rx, 0, NET_RXQ, true)) != NULL ||
        (err = setup_queue(&nd.tx, 1, NET_TXQ, false)) != NULL) {
        return err;
    }
    // MAC-Adresse: vom Gerät — oder eine feste "lokal verwaltete" (Bit 1 im ersten Byte), wenn es keine nennt
    if ((got & (1ull << F_NET_MAC)) && nd.r.cfg_len >= 6) {
        uint8_t g;
        do {
            g = vr8(nd.r.common, VC_GEN);
            for (int i = 0; i < 6; i++) {
                nd.mac[i] = vr8(nd.r.cfg, (uint32_t)i);
            }
        } while (g != vr8(nd.r.common, VC_GEN));
    } else {
        static const uint8_t fixed[6] = { 0x02, 0x00, 0x00, 0x76, 0x6F, 0x64 };    // 02:..:"vod"
        memcpy(nd.mac, fixed, 6);
    }
    // Alle Empfangspuffer anbieten — dann los
    for (uint16_t i = 0; i < nd.rx.size; i++) {
        offer(&nd.rx, i);
    }
    vw8(nd.r.common, VC_STATUS, VS_ACKNOWLEDGE | VS_DRIVER | VS_FEATURES_OK | VS_DRIVER_OK);
    kick(&nd.rx);
    TRACE(TC_DEV, "virtio-net: MAC %06lx%06lx, %lu Empfangs- und %lu Sendepuffer",
          (uint64_t)nd.mac[0] << 16 | (uint64_t)nd.mac[1] << 8 | nd.mac[2],
          (uint64_t)nd.mac[3] << 16 | (uint64_t)nd.mac[4] << 8 | nd.mac[5], (uint64_t)nd.rx.size, (uint64_t)nd.tx.size);
    if (!nd.msix) {
        TRACE(TC_DEV, "virtio-net: kein MSI-X — der Scheduler fragt den used-Ring ab");
    }
    return NULL;
}

void net_init(void) {
    for (uint32_t i = 0; i < pci_count(); i++) {
        struct pci_device *p = pci_get(i);
        if (p->vendor != VIRTIO_VENDOR || (p->device != VIRTIO_NET_MODERN && p->device != VIRTIO_NET_LEGACY)) {
            continue;
        }
        memset(&nd, 0, sizeof nd);
        const char *err = setup(p);
        if (err != NULL) {
            if (nd.r.common != NULL) {
                vw8(nd.r.common, VC_STATUS, VS_FAILED);
            }
            pci_write16(p, 0x04, pci_read16(p, 0x04) & ~(1 << 2));  // kein DMA mehr (Seiten bleiben liegen)
            init_error = err;
            TRACE(TC_DEV, "virtio-net %02lx:%02lx.%lx nicht in Betrieb", (uint64_t)p->bus, (uint64_t)p->dev,
                  (uint64_t)p->fn);
            memset(&nd, 0, sizeof nd);
            continue;
        }
        p->driver = "virtio-net";
        nd.present = true;
        return;                         // eine Karte reicht
    }
}

bool net_present(void)                   { return nd.present; }
const char *net_init_error(void)         { return init_error; }
const uint8_t *net_mac(void)             { return nd.mac; }
bool net_uses_msix(void)                 { return nd.msix; }
const struct pci_device *net_pci(void)   { return nd.pci; }
uint16_t net_rx_size(void)               { return nd.rx.size; }
uint16_t net_tx_size(void)               { return nd.tx.size; }
uint32_t net_tx_inflight(void)           { return nd.tx_inflight; }
const struct net_stats *net_stats(void)  { return &nd.st; }

bool net_pending(void) {
    return nd.present && *(volatile uint16_t *)&nd.rx.used->idx != nd.rx.last_used;
}

uint32_t net_recv(void *out, uint32_t max) {
    if (!nd.present) {
        return 0;
    }
    struct queue *q = &nd.rx;
    uint64_t f = irq_save();
    for (;;) {
        uint16_t idx = *(volatile uint16_t *)&q->used->idx;
        if (idx == q->last_used) {
            irq_restore(f);
            return 0;
        }
        vbarrier();     // erst idx lesen, dann den Eintrag (x86 ordnet Lesezugriffe, der Compiler nicht)
        struct vq_used_elem e = q->used->ring[q->last_used % q->size];
        q->last_used++;
        if (e.id >= q->size) {
            nd.st.rx_bad++;             // kein Deskriptor von uns: nichts zurückzulegen
            continue;
        }
        if (e.len < HDR + NET_FRAME_MIN || e.len > BUF) {
            nd.st.rx_bad++;             // zu kurz für Ethernet (oder unmöglich lang): verwerfen
            offer(q, (uint16_t)e.id);
            kick(q);
            continue;
        }
        uint32_t len = e.len - HDR;
        uint32_t n = len < max ? len : max;
        memcpy(out, q->buf[e.id] + HDR, n);
        nd.st.rx_frames++;
        nd.st.rx_bytes += len;
        offer(q, (uint16_t)e.id);       // Puffer gleich wieder anbieten
        kick(q);
        irq_restore(f);
        return n;
    }
}

/* Fertig gesendete Puffer zurücknehmen */
static void reclaim_tx(void) {
    struct queue *q = &nd.tx;
    while (*(volatile uint16_t *)&q->used->idx != q->last_used) {
        vbarrier();
        uint32_t id = q->used->ring[q->last_used % q->size].id;
        q->last_used++;
        if (id < q->size && nd.tx_busy[id]) {
            nd.tx_busy[id] = false;
            nd.tx_inflight--;
        }
    }
}

int net_send(const void *data, uint32_t len) {
    if (!nd.present || len < NET_FRAME_MIN || len > NET_FRAME_MAX) {
        nd.st.tx_bad++;
        return -1;
    }
    struct queue *q = &nd.tx;
    uint64_t f = irq_save();
    reclaim_tx();
    int s = -1;
    for (uint16_t i = 0; i < q->size; i++) {
        if (!nd.tx_busy[i]) {
            s = i;
            break;
        }
    }
    if (s < 0) {
        nd.st.tx_full++;
        irq_restore(f);
        return -2;
    }
    uint8_t *b = q->buf[s];
    memset(b, 0, HDR);                  // keine Prüfsumme abladen, keine Segmente
    memcpy(b + HDR, data, len);
    uint32_t wire = len;
    if (wire < 60) {
        memset(b + HDR + len, 0, 60 - len);     // Ethernet: mindestens 60 Bytes (ohne Prüfsumme am Ende)
        wire = 60;
    }
    q->desc[s].len = HDR + wire;
    nd.tx_busy[s] = true;
    nd.tx_inflight++;
    offer(q, (uint16_t)s);
    kick(q);
    nd.st.tx_frames++;
    nd.st.tx_bytes += len;
    irq_restore(f);
    return 0;
}
