#include "chan.h"
#include "heap.h"
#include "kstring.h"
#include "trace.h"

/*
 * Nachrichtenkanäle.
 *
 * Ein Kanal hat zwei Enden, jedes ein eigenes Kernel-Objekt:
 *   Empfangsende  (chan.new liefert es)   recv, take, pending, sender
 *   Sendeende     (sender(rx) liefert es) send
 * Beide zeigen auf dieselbe Warteschlange. Gibt es kein Sendeende mehr
 * (alle Handles darauf geschlossen) und ist die Schlange leer, liefert recv
 * -1 ("Ende"). Gibt es kein Empfangsende mehr, ist send ein Fehler.
 *
 * Eine Nachricht trägt bis zu 256 Bytes und bis zu 4 Handles. Unterwegs hält
 * die Nachricht selbst einen Verweis auf die Objekte; beim Empfang landen die
 * Handles in der Tabelle des Empfängers (mit den Rechten, die sie beim
 * Absender hatten — weitergeben setzt dort R_TRANSFER voraus).
 */

#define QUEUE 8
#define MSG_BYTES 256
#define MSG_HANDLES 4

struct msg {
    uint32_t     len;
    uint8_t      data[MSG_BYTES];
    uint8_t      nh;
    struct kobj *obj[MSG_HANDLES];
    uint32_t     rights[MSG_HANDLES];
};

struct chan {
    struct kobj rx, tx;         // die beiden Enden
    struct msg  q[QUEUE];
    uint32_t    head, count;
    bool        rx_alive, tx_alive;
    uint64_t    sent, received;
};

static void chan_maybe_free(struct chan *c) {
    if (!c->rx_alive && !c->tx_alive) {
        // übrig gebliebene Nachrichten: ihre Handles freigeben
        for (uint32_t k = 0; k < c->count; k++) {
            struct msg *m = &c->q[(c->head + k) % QUEUE];
            for (uint8_t i = 0; i < m->nh; i++) {
                kobj_put(m->obj[i]);
            }
        }
        kfree(c);
    }
}

static void rx_release(struct kobj *o) {
    struct chan *c = o->data;
    c->rx_alive = false;
    chan_maybe_free(c);
}

static void tx_release(struct kobj *o) {
    struct chan *c = o->data;
    c->tx_alive = false;
    chan_maybe_free(c);
}

cap_handle chan_new(struct vm_task *t, const char **err) {
    struct chan *c = kzalloc(sizeof *c);
    if (c == NULL) {
        *err = "chan.new: kein Speicher";
        return CAP_HANDLE_NONE;
    }
    c->rx = (struct kobj){ .type = KOBJ_CHANNEL, .name = "Kanal (Empfang)", .release = rx_release, .data = c };
    c->tx = (struct kobj){ .type = KOBJ_CHANNEL, .name = "Kanal (Senden)", .release = tx_release, .data = c };
    c->rx_alive = true;
    c->tx_alive = false;        // erst sender() legt ein Sendeende an
    cap_handle h = cap_install(&t->caps, &c->rx, CAP_R_READ | CAP_R_TRANSFER);
    if (h == CAP_HANDLE_NONE) {
        kfree(c);
        *err = "chan.new: Handle-Tabelle ist voll";
        return CAP_HANDLE_NONE;
    }
    TRACE(TC_VM, "Kanal angelegt");
    return h;
}

static bool is_rx(struct cap_entry *e) {
    return e->obj == &((struct chan *)e->obj->data)->rx;
}

const char *chan_send(struct vm_task *t, cap_handle h, uint64_t adr, uint64_t len, const cap_handle *hs,
                      uint8_t n) {
    struct cap_entry *e;
    const char *err = cap_lookup(&t->caps, h, CAP_R_WRITE, &e);
    if (err != NULL) {
        return err;
    }
    if (e->obj->type != KOBJ_CHANNEL || is_rx(e)) {
        return "chan.send: das ist kein Sendeende eines Kanals";
    }
    struct chan *c = e->obj->data;
    if (!c->rx_alive) {
        return "chan.send: niemand empfängt mehr auf diesem Kanal";
    }
    if (len > MSG_BYTES) return "chan.send: höchstens 256 Bytes pro Nachricht";
    if (n > MSG_HANDLES) return "chan.send: höchstens 4 Handles pro Nachricht";
    if (!vm_mem_range(t, adr, len)) return "chan.send: Text liegt außerhalb des Programmspeichers";
    struct cap_entry *es[MSG_HANDLES];
    for (uint8_t i = 0; i < n; i++) {
        err = cap_lookup(&t->caps, hs[i], CAP_R_TRANSFER, &es[i]);
        if (err != NULL) {
            return "chan.send: ein Handle darf nicht weitergegeben werden (Recht fehlt)";
        }
    }
    if (c->count == QUEUE) {
        t->block = BLOCK_SEND;      // Schlange voll: warten, bis der Empfänger abholt
        t->block_obj = e->obj;
        return VM_WOULD_BLOCK;
    }
    t->block = BLOCK_NONE;
    struct msg *m = &c->q[(c->head + c->count) % QUEUE];
    m->len = (uint32_t)len;
    memcpy(m->data, t->mem + adr, len);
    m->nh = n;
    for (uint8_t i = 0; i < n; i++) {
        m->obj[i] = es[i]->obj;
        m->rights[i] = es[i]->rights;
        kobj_get(es[i]->obj);       // unterwegs hält die Nachricht das Objekt am Leben
    }
    c->count++;
    c->sent++;
    return NULL;
}

const char *chan_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out) {
    if (e->obj->type != KOBJ_CHANNEL) {
        return "unbekannter Objekttyp";
    }
    struct chan *c = e->obj->data;
    if (!is_rx(e)) {
        return "Sendeende: nur chan.send ist möglich";
    }
    if (op == 1 && n == 2) {                        // recv(adr, max) -> Länge, -1 = Ende
        if (!vm_mem_range(t, a[0], a[1])) return "recv: Ziel liegt außerhalb des Programmspeichers";
        if (c->count == 0) {
            if (!c->tx_alive) {
                t->block = BLOCK_NONE;
                *out = (uint64_t)-1;                // kein Sender mehr: Ende
                return NULL;
            }
            t->block = BLOCK_RECV;
            t->block_obj = e->obj;
            return VM_WOULD_BLOCK;
        }
        struct msg *m = &c->q[c->head];
        if (cap_count(&t->caps) + m->nh > CAP_SLOTS) {
            return "recv: kein Platz in der Handle-Tabelle für die mitgeschickten Handles";
        }
        t->block = BLOCK_NONE;
        uint64_t len = m->len < a[1] ? m->len : a[1];   // zu langes wird abgeschnitten
        memcpy(t->mem + a[0], m->data, len);
        // Handles in die eigene Tabelle übernehmen; "take(i)" gibt sie dem Programm
        t->inbox_n = m->nh;
        for (uint8_t i = 0; i < m->nh; i++) {
            t->inbox[i] = cap_install(&t->caps, m->obj[i], m->rights[i]);
            kobj_put(m->obj[i]);        // der Verweis der Nachricht geht an das neue Handle über
        }
        c->head = (c->head + 1) % QUEUE;
        c->count--;
        c->received++;
        *out = len;
        return NULL;
    }
    if (op == 3 && n == 0) {                        // pending() -> wartende Nachrichten
        *out = c->count;
        return NULL;
    }
    if (op == 4 && n == 0) {                        // handles() -> Handles in der zuletzt empfangenen
        *out = t->inbox_n;
        return NULL;
    }
    return "Kanal kennt diese Operation nicht";
}

const char *chan_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out) {
    if (e->obj->type != KOBJ_CHANNEL || !is_rx(e)) {
        return "diese Operation liefert kein Handle";
    }
    struct chan *c = e->obj->data;
    if (op == 1 && n == 1) {                        // take(i): i-tes Handle der zuletzt empfangenen Nachricht
        if (a[0] >= t->inbox_n || t->inbox[a[0]] == CAP_HANDLE_NONE) {
            return "take: so viele Handles hatte die letzte Nachricht nicht";
        }
        *out = t->inbox[a[0]];
        t->inbox[a[0]] = CAP_HANDLE_NONE;           // jedes nur einmal herausgeben
        return NULL;
    }
    if (op == 2 && n == 0) {                        // sender(): neues Sendeende zu diesem Kanal
        bool was_alive = c->tx_alive;
        c->tx_alive = true;
        *out = cap_install(&t->caps, &c->tx, CAP_R_WRITE | CAP_R_TRANSFER);
        if (*out == CAP_HANDLE_NONE) {
            c->tx_alive = was_alive;
            return "Handle-Tabelle ist voll";
        }
        return NULL;
    }
    return "Kanal kennt diese Operation nicht";
}

bool chan_wakeable(struct vm_task *t) {
    if (t->block != BLOCK_SEND && t->block != BLOCK_RECV) {
        return false;
    }
    struct chan *c = t->block_obj->data;
    if (t->block == BLOCK_RECV) {
        return c->count > 0 || !c->tx_alive;
    }
    return c->count < QUEUE || !c->rx_alive;
}
