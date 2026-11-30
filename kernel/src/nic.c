#include "nic.h"
#include "chan.h"
#include "ckpt.h"
#include "event.h"
#include "net.h"
#include "task.h"
#include "trace.h"

/* Die Netzkarte als Capability-Objekt (nic.h). Gibt es einmal, wie Konsole und Uhr. */

static struct kobj nic_obj = { .type = KOBJ_NIC, .refs = 1, .name = "Netzkarte" };

/* Etappe 20: die notify-Bindung ist eine allgemeine Ereignisquelle (event.h) */
struct ev_source nic_source = { .type = KOBJ_NIC, .what = "Netzkarte: Rahmen da", .ready = net_pending };
static struct nic_info info;

struct kobj *kobj_nic(void) {
    return net_present() ? &nic_obj : NULL;
}

struct kobj *nic_object(void) {
    return &nic_obj;
}

const struct nic_info *nic_info(void) {
    info.bound = event_source_bound(&nic_source);  // (löst eine Bindung, deren Empfänger weg ist — die Vorführung)
    info.owner = nic_source.owner;
    info.events = nic_source.events;
    return &info;
}

const char *nic_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                     uint64_t *out) {
    (void)e;
    if (op == 0 && n == 0) {                    // mac()
        const uint8_t *m = net_mac();
        uint64_t v = 0;
        for (int i = 0; i < 6 && net_present(); i++) {
            v = v << 8 | m[i];
        }
        *out = v;
        return NULL;
    }
    if (op == 1 && n == 2) {                    // recv(adr, max)
        if (!vm_mem_range(t, a[0], a[1])) {
            return "nic.recv: Ziel liegt außerhalb des Programmspeichers";
        }
        if (a[1] < 14) {
            // Sonst verschwände ein Rahmen, und 0 hieße zugleich "keiner da" (Review-Fund)
            return "nic.recv: Puffer kleiner als ein Ethernet-Kopf (14 Bytes)";
        }
        uint32_t max = a[1] < NET_FRAME_MAX ? (uint32_t)a[1] : NET_FRAME_MAX;
        *out = net_recv(t->mem + a[0], max);
        return NULL;
    }
    if (op == 2 && n == 2) {                    // send(adr, len)
        if (!vm_mem_range(t, a[0], a[1])) {
            return "nic.send: Rahmen liegt außerhalb des Programmspeichers";
        }
        *out = (uint64_t)(int64_t)net_send(t->mem + a[0], a[1] > NET_FRAME_MAX ? NET_FRAME_MAX + 1 : (uint32_t)a[1]);
        return NULL;
    }
    if (op == 3 && n == 1) {                    // count(i)
        const struct net_stats *s = net_stats();
        switch (a[0]) {
        case 0:  *out = s->rx_frames; break;
        case 1:  *out = s->tx_frames; break;
        case 2:  *out = s->tx_full; break;
        case 3:  *out = s->rx_bad; break;
        case 4:  *out = s->irqs; break;
        default: *out = (uint64_t)-1; break;
        }
        return NULL;
    }
    return "Netzkarte kennt diese Operation nicht";
}
