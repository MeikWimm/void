#include "nic.h"
#include "chan.h"
#include "ckpt.h"
#include "event.h"
#include "net.h"
#include "task.h"
#include "trace.h"

/* Die Netzkarte als Capability-Objekt (nic.h). Gibt es einmal, wie Konsole und Uhr. */

static struct kobj nic_obj = { .type = KOBJ_NIC, .refs = 1, .name = "Netzkarte" };

/* Die notify-Bindung: Sendeende + die Widerrufer von Netzkarte und Sendeende */
static struct cap_ref  bind;
static uint64_t        bind_tag;
static struct nic_info info;

struct kobj *kobj_nic(void) {
    return net_present() ? &nic_obj : NULL;
}

struct kobj *nic_object(void) {
    return &nic_obj;
}

static bool bound(void);

const struct nic_info *nic_info(void) {
    info.bound = bound();           // (löst eine Bindung, deren Empfänger weg ist — z. B. die Vorführung)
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

void nic_bind(struct vm_task *t, struct cap_ref *ref, uint64_t tag) {
    struct cap_ref old = bind;
    bind = *ref;
    *ref = (struct cap_ref){ 0 };
    cap_ref_release(&old);
    bind_tag = tag;
    info.owner = t->owner ? ((struct task *)t->owner)->id : 0;
    TRACE(TC_DEV, "Netzkarte: empfangene Rahmen melden sich ab jetzt als Nachricht bei Task %lu (Marke %lu)",
          (uint64_t)info.owner, tag);
}

/* Lebt die Bindung noch? Sonst lösen (der Zuhörer ist weg). */
static bool bound(void) {
    if (bind.obj == NULL) {
        return false;
    }
    if (!chan_kernel_alive(bind.obj)) {
        cap_ref_release(&bind);
        return false;
    }
    return true;
}

bool nic_event_due(void) {
    // Nur EINE Nachricht unterwegs: wartet schon eine (oder ist sie gerade zurückgehalten), reicht das —
    // der Zuhörer holt beim Abarbeiten alle Rahmen ab, bis recv 0 liefert
    // Hält der Kanal schon 32 Kernel-Nachrichten zurück, ginge diese verloren — dann nicht jedes Mal
    // neu versuchen (sonst schliefe der Scheduler nie, Review-Fund), sondern warten, bis er abholt
    return net_pending() && bound() && !chan_kernel_has(bind.obj, bind_tag) && !chan_kernel_full(bind.obj);
}

void nic_tick(void) {
    if (!nic_event_due()) {
        return;
    }
    info.events++;
    if (info.events <= 4) {             // nicht jedes Mal: der Trace soll nicht volllaufen
        TRACE(TC_DEV, "Netzkarte: Rahmen da — Nachricht (Marke %lu) an den gebundenen Kanal", bind_tag);
    }
    kobj_get(bind.obj);
    event_post(bind.obj, bind_tag);
}

bool nic_external(const struct kobj *rx) {
    return bind.obj != NULL && chan_same(bind.obj, rx);
}

uint32_t nic_revoke_sweep(const struct cap_cut *w, struct cap_drops *d) {
    return cap_ref_cut(&bind, w, d) ? 1 : 0;
}

/* ===== Etappe 15: die Bindung sichern und laden ============================= */

void nic_ckpt_collect(struct ckpt_w *w) {
    ckpt_collect_ref(w, &bind);
}

void nic_ckpt_save(struct ckpt_w *w) {
    ckpt_wref(w, &bind);
    ckpt_w64(w, bind_tag);
    ckpt_w32(w, (uint32_t)info.owner);
}

static struct cap_ref pending_ref;
static uint64_t       pending_tag;
static int            pending_owner;

void nic_ckpt_load(struct ckpt_r *r) {
    ckpt_rref(r, &pending_ref);
    pending_tag = ckpt_r64(r);
    pending_owner = (int)ckpt_r32(r);
    if (pending_ref.obj != NULL && !chan_is_tx(pending_ref.obj)) {
        ckpt_fail(r, "Bindung der Netzkarte zeigt nicht auf ein Sendeende");
    }
}

/* Erst wenn die ganze Welt geladen ist, gilt die Bindung. Rahmen, die vor der Sicherung unterwegs
   waren, sind verloren — wie bei jedem Netz: wer zuverlässig will, wiederholt. */
void nic_ckpt_end(bool ok) {
    if (!ok) {
        cap_ref_release(&pending_ref);
        return;
    }
    cap_ref_release(&bind);
    bind = pending_ref;
    pending_ref = (struct cap_ref){ 0 };
    bind_tag = pending_tag;
    info.owner = pending_owner;
}
