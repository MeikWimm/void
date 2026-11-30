#include "mouse.h"
#include "cpu.h"
#include "event.h"
#include "gfx.h"
#include "idt.h"
#include "kstring.h"
#include "mm.h"
#include "pci.h"
#include "pmm.h"
#include "trace.h"
#include "virtio.h"

/* virtio-tablet als Zeiger (mouse.h). */

#define VIRTIO_INPUT_DEV 0x1052         // 0x1040 + Gerätetyp 18 (Eingabe); virtio-input gibt es nur "modern"

/* Geräte-Fenster: was man wissen will, schreibt man in select/subsel und liest dann ab Byte 8 */
#define CFG_SELECT   0
#define CFG_SUBSEL   1
#define CFG_SIZE     2
#define CFG_DATA     8
#define SEL_EV_BITS  0x11               // welche Codes gibt es für Ereignistyp subsel?
#define SEL_ABS_INFO 0x12               // Bereich der Achse subsel: min, max, fuzz, flat, res (je 32 Bit)

#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define ABS_X  0
#define ABS_Y  1
#define REL_WHEEL 8
#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112

#define NBUF   64                       // Ereignis-Puffer à 8 Bytes in der Virtqueue
#define QUEUE  32                       // fertige Zeiger-Ereignisse für das Programm
#define VEC_MOUSE 0x5D

/* Eine Seite: 0 Deskriptoren (64 × 16), 1024 avail, 1536 used, 2560 die 64 Ereignis-Puffer */
#define OFF_DESC  0
#define OFF_AVAIL 1024
#define OFF_USED  1536
#define OFF_BUF   2560

struct vin_event {
    uint16_t type, code;
    uint32_t value;
};

struct ptr_event {
    int32_t  x, y;
    uint32_t buttons;
    int32_t  wheel;
};

static struct kobj mouse_obj = { .type = KOBJ_POINTER, .refs = 1, .name = "Zeiger" };

static struct {
    struct virtio_regs r;
    struct vq_desc    *desc;
    struct vq_avail   *avail;
    struct vq_used    *used;
    struct vin_event  *buf;
    uint64_t           phys;
    uint16_t           size, last_used, notify_off;
    int32_t            min_x, max_x, min_y, max_y;
    // im Aufbau: was seit dem letzten EV_SYN kam
    int32_t            x, y, wheel;
    uint32_t           buttons;
    struct ptr_event   q[QUEUE];
    uint32_t           head, count;
    bool               last_motion;     // das letzte Ereignis in q ist eine reine Bewegung (zusammenfassbar)
    uint32_t           prev_buttons;    // Tasten beim letzten EV_SYN
} m;

static struct mouse_stats st;
static const char *init_error;

static bool mouse_ready(void);

/* "Es gibt Zeiger-Ereignisse" als Nachricht (event.h) */
struct ev_source mouse_source = { .type = KOBJ_POINTER, .what = "Zeiger: Ereignisse da", .ready = mouse_ready };

const struct mouse_stats *mouse_stats(void) {
    st.x = m.x;
    st.y = m.y;
    st.buttons = m.buttons;
    return &st;
}

const char *mouse_init_error(void) {
    return init_error;
}

struct kobj *kobj_mouse(void) {
    return st.present ? &mouse_obj : NULL;
}

struct kobj *mouse_object(void) {
    return &mouse_obj;
}

static void mouse_irq(struct interrupt_frame *f) {
    (void)f;
    st.irqs++;          // abgeholt wird im Scheduler (event_tick -> mouse_ready) und bei recv
}

static void offer(uint16_t id) {
    m.avail->ring[m.avail->idx % m.size] = id;
    vbarrier();
    *(volatile uint16_t *)&m.avail->idx = m.avail->idx + 1;
    vmfence();
}

static void kick(void) {
    if (!(m.used->flags & VQ_USED_NO_NOTIFY)) {
        vw16(m.r.notify, (uint32_t)m.notify_off * m.r.notify_mult, 0);
    }
}

/* Gerätewert auf Bildschirm-Koordinaten (0 .. Breite-1) */
static int32_t scale(uint32_t v, int32_t lo, int32_t hi, uint32_t screen) {
    int64_t span = (int64_t)hi - lo + 1;
    int64_t p = (int64_t)(int32_t)v - lo;
    if (span <= 0 || screen == 0) {
        return (int32_t)v;
    }
    if (p < 0) p = 0;
    if (p >= span) p = span - 1;
    return (int32_t)(p * screen / span);
}

/* EV_SYN: was seit dem letzten kam, ist ein Ereignis. Reine Bewegungen (gleiche Tasten, kein Rad) fasst
   es mit einer wartenden reinen Bewegung zusammen — ein Klick behält so immer seine Position. */
static void commit(void) {
    bool motion = m.buttons == m.prev_buttons && m.wheel == 0;
    struct ptr_event e = { m.x, m.y, m.buttons, m.wheel };
    m.wheel = 0;
    m.prev_buttons = m.buttons;
    if (motion && m.count > 0 && m.last_motion) {
        m.q[(m.head + m.count - 1) % QUEUE] = e;
        st.merged++;
        return;
    }
    if (m.count == QUEUE) {
        // Niemand holt ab: das Neue ersetzt das Letzte — so stimmt wenigstens der Zustand (Tasten, Position),
        // aus dem der Desktop Drücken und Loslassen ableitet (Review-Fund: sonst ginge ein Loslassen verloren)
        m.q[(m.head + m.count - 1) % QUEUE] = e;
        m.last_motion = false;
        st.dropped++;
        return;
    }
    m.q[(m.head + m.count) % QUEUE] = e;
    m.count++;
    m.last_motion = motion;
    st.events++;
}

/* used-Ring abarbeiten: Rohereignisse zu Zeiger-Ereignissen (mit irq_save — auch aus dem Scheduler) */
static void poll(void) {
    if (!st.present) {
        return;
    }
    uint64_t f = irq_save();
    const struct gfx_stats *g = gfx_stats();
    bool any = false;
    while (*(volatile uint16_t *)&m.used->idx != m.last_used) {
        vbarrier();
        uint32_t id = m.used->ring[m.last_used % m.size].id;
        m.last_used++;
        if (id >= m.size) {
            continue;
        }
        struct vin_event ev = m.buf[id];
        offer((uint16_t)id);
        any = true;
        st.raw++;
        if (ev.type == EV_ABS && ev.code == ABS_X) {
            m.x = scale(ev.value, m.min_x, m.max_x, g->width);
        } else if (ev.type == EV_ABS && ev.code == ABS_Y) {
            m.y = scale(ev.value, m.min_y, m.max_y, g->height);
        } else if (ev.type == EV_KEY && ev.code >= BTN_LEFT && ev.code <= BTN_MIDDLE) {
            uint32_t bit = ev.code == BTN_LEFT ? 1 : ev.code == BTN_RIGHT ? 2 : 4;
            m.buttons = ev.value ? m.buttons | bit : m.buttons & ~bit;
        } else if (ev.type == EV_REL && ev.code == REL_WHEEL) {
            m.wheel += (int32_t)ev.value;
        } else if (ev.type == EV_SYN) {
            commit();
        }
    }
    if (any) {
        kick();
    }
    irq_restore(f);
}

static bool mouse_ready(void) {
    poll();
    return m.count > 0;
}

static void abs_range(uint8_t axis, int32_t *lo, int32_t *hi) {
    vw8(m.r.cfg, CFG_SELECT, SEL_ABS_INFO);
    vw8(m.r.cfg, CFG_SUBSEL, axis);
    if (vr8(m.r.cfg, CFG_SIZE) >= 8) {
        *lo = (int32_t)vr32(m.r.cfg, CFG_DATA);
        *hi = (int32_t)vr32(m.r.cfg, CFG_DATA + 4);
    } else {
        *lo = 0;
        *hi = 0x7FFF;                   // so meldet QEMUs Tablet
    }
}

static const char *setup(struct pci_device *p) {
    if (!virtio_find_regs(p, &m.r) || m.r.cfg_len < CFG_DATA + 8) {
        return "keine moderne virtio-Schnittstelle";
    }
    // Ist es ein Zeiger (hat es absolute Achsen)? Eine virtio-Tastatur hätte keine
    vw8(m.r.cfg, CFG_SELECT, SEL_EV_BITS);
    vw8(m.r.cfg, CFG_SUBSEL, EV_ABS);
    if (vr8(m.r.cfg, CFG_SIZE) == 0) {
        return "kein Zeiger (keine absoluten Achsen)";
    }
    pci_enable(p);
    uint64_t got;
    const char *err = virtio_negotiate(&m.r, 0, &got);
    if (err != NULL) {
        return err;
    }
    abs_range(ABS_X, &m.min_x, &m.max_x);
    abs_range(ABS_Y, &m.min_y, &m.max_y);
    st.abs_max_x = m.max_x;
    st.abs_max_y = m.max_y;
    vw16(m.r.common, VC_MSIX, VIRTIO_NO_VECTOR);
    if (pci_msix_setup(p, 0, VEC_MOUSE)) {
        idt_set_handler(VEC_MOUSE, mouse_irq);
        st.msix = true;
    }
    // Virtqueue 0: Ereignisse (Gerät -> Treiber). Die Status-Queue (1) brauchen wir nicht (LEDs).
    vw16(m.r.common, VC_QSELECT, 0);
    uint16_t max = vr16(m.r.common, VC_QSIZE);
    m.size = max < NBUF ? max : NBUF;
    if (m.size < 4 || (m.size & (m.size - 1)) != 0) {
        return "Warteschlange zu klein oder keine Zweierpotenz";
    }
    vw16(m.r.common, VC_QSIZE, m.size);
    m.phys = pmm_alloc_zero();
    if (m.phys == 0) {
        return "kein Speicher für die Warteschlange";
    }
    uint8_t *page = phys_to_virt(m.phys);
    m.desc = (struct vq_desc *)(page + OFF_DESC);
    m.avail = (struct vq_avail *)(page + OFF_AVAIL);
    m.used = (struct vq_used *)(page + OFF_USED);
    m.buf = (struct vin_event *)(page + OFF_BUF);
    for (uint16_t i = 0; i < m.size; i++) {
        m.desc[i] = (struct vq_desc){ m.phys + OFF_BUF + i * sizeof(struct vin_event), sizeof(struct vin_event),
                                      VQ_D_WRITE, 0 };
    }
    vw64(m.r.common, VC_QDESC, m.phys + OFF_DESC);
    vw64(m.r.common, VC_QDRIVER, m.phys + OFF_AVAIL);
    vw64(m.r.common, VC_QDEVICE, m.phys + OFF_USED);
    m.notify_off = vr16(m.r.common, VC_QNOTIFYOFF);
    if ((uint64_t)m.notify_off * m.r.notify_mult + 2 > m.r.notify_len) {
        return "Notify-Register liegt außerhalb seines Fensters";
    }
    if (st.msix) {
        vw16(m.r.common, VC_QMSIX, 0);
        if (vr16(m.r.common, VC_QMSIX) != 0) {
            vw16(m.r.common, VC_QMSIX, VIRTIO_NO_VECTOR);
            st.msix = false;            // dann eben abfragen
        }
    }
    vw16(m.r.common, VC_QENABLE, 1);
    for (uint16_t i = 0; i < m.size; i++) {
        offer(i);
    }
    vw8(m.r.common, VC_STATUS, VS_ACKNOWLEDGE | VS_DRIVER | VS_FEATURES_OK | VS_DRIVER_OK);
    st.present = true;
    kick();
    TRACE(TC_DEV, "virtio-tablet: Achsen 0..%lu × 0..%lu, %lu Puffer, MSI-X %lu", (uint64_t)m.max_x, (uint64_t)m.max_y,
          (uint64_t)m.size, (uint64_t)st.msix);
    return NULL;
}

void mouse_init(void) {
    for (uint32_t i = 0; i < pci_count(); i++) {
        struct pci_device *p = pci_get(i);
        if (p->vendor != VIRTIO_VENDOR || p->device != VIRTIO_INPUT_DEV || p->driver != NULL) {
            continue;
        }
        memset(&m, 0, sizeof m);
        const char *err = setup(p);
        if (err != NULL) {
            if (m.r.common != NULL) {
                vw8(m.r.common, VC_STATUS, VS_FAILED);
            }
            pci_write16(p, 0x04, pci_read16(p, 0x04) & ~(1 << 2));
            init_error = err;
            st.present = false;
            memset(&m, 0, sizeof m);
            continue;
        }
        p->driver = "virtio-tablet";
        return;
    }
}

const char *mouse_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       uint64_t *out) {
    (void)e;
    if (op == 0 && n == 2) {                    // recv(adr, max)
        if (a[1] < MOUSE_EVENT_BYTES) {
            return "mouse.recv: Puffer kleiner als ein Ereignis (32 Bytes)";
        }
        if (!vm_mem_range(t, a[0], MOUSE_EVENT_BYTES)) {
            return "mouse.recv: Ziel liegt außerhalb des Programmspeichers";
        }
        poll();
        *out = 0;
        uint64_t f = irq_save();
        if (m.count > 0) {
            struct ptr_event ev = m.q[m.head];
            m.head = (m.head + 1) % QUEUE;
            m.count--;
            if (m.count == 0) {
                m.last_motion = false;  // das Abgeholte darf nicht mehr verändert werden
            }
            int64_t v[4] = { ev.x, ev.y, ev.buttons, ev.wheel };
            memcpy(t->mem + a[0], v, sizeof v);
            *out = MOUSE_EVENT_BYTES;
        }
        irq_restore(f);
        return NULL;
    }
    if (op == 1 && n == 0) {                    // present()
        *out = st.present;
        return NULL;
    }
    return "Zeiger kennt diese Operation nicht";
}
