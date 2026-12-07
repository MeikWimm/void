#include "chan.h"
#include "timer.h"
#include "heap.h"
#include "kstring.h"
#include "trace.h"
#include "ckpt.h"
#include "hlist.h"
#include "bank.h"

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
 * Eine Nachricht trägt bis zu 1536 Bytes (bis Etappe 21: 256 — seit 22 passt ein ganzes Ethernet-
 * Paket hinein: DHCP, DNS, später TCP) und bis zu 4 Handles. Unterwegs hält
 * die Nachricht selbst einen Verweis auf die Objekte; beim Empfang landen die
 * Handles in der Tabelle des Empfängers (mit den Rechten, die sie beim
 * Absender hatten — weitergeben setzt dort R_TRANSFER voraus).
 *
 * Etappe 18: Marken. sender(rx, marke) legt ein Handle auf das Sendeende an, in das eine Zahl fest
 * eingebaut ist (wie die Badges in seL4 oder die Schlüsseldaten eines Start-Schlüssels in KeyKOS).
 * Jede Nachricht, die darüber geschickt wird, trägt diese Marke; der Empfänger liest sie mit
 * badge(rx). Prägen kann nur, wer das Empfangsende hat — für alle anderen ist die Marke weder
 * sichtbar noch änderbar. So erkennt ein Dienst unfälschbar, über welches Handle eine Anfrage
 * kam (die Ablage: welche Schublade). Kernel-Nachrichten (notify) und sender(rx) haben Marke 0.
 *
 * Keine Kreise: Empfangsenden dürfen nicht in Nachrichten reisen (nur per
 * spawn), und stirbt ein Empfangsende, werden seine wartenden Nachrichten
 * sofort verworfen. Damit kann keine Nachricht ihren eigenen Kanal am Leben
 * halten, und Freigaben verschachteln sich höchstens drei Ebenen tief (seit Etappe 16:
 * Empfangsende -> Nachricht -> Handle-Liste -> Sendeende oder Task).
 */

#define QUEUE 8
#define MSG_BYTES 1536
#define MSG_HANDLES 4

struct msg {
    uint32_t     len;
    uint8_t      data[MSG_BYTES];
    uint8_t      nh;
    struct cap_ref h[MSG_HANDLES];      // mit Rechten und Widerrufern, wie beim Absender
    uint64_t     badge;                 // Etappe 18: Marke des Sendeendes (0: ohne, oder vom Kernel)
};

#define KQUEUE 32       // Kernel-Nachrichten (notify), die gerade nicht in die Schlange passen

struct chan {
    struct kobj rx, tx;         // die beiden Enden
    struct msg  q[QUEUE];
    uint32_t    head, count;
    // Überlauf für Kernel-Nachrichten: gehört zum Kanal — läuft er voll, trifft es nur diesen Kanal
    uint64_t    ktag[KQUEUE];
    uint32_t    khead, kcount;
    bool        rx_alive, tx_alive;
    uint64_t    sent, received;
    struct chan *prev, *next;   // Etappe 13: alle Kanäle — der Widerruf sucht auch in wartenden Nachrichten
    uint32_t    ckpt_idx;       // Etappe 15: Nummer in der Sicherung
    struct bank_charge ch;      // Etappe 17: aus der Bank dessen bezahlt, der ihn angelegt hat
};

static struct chan *all;
static uint64_t st_minted, st_badged;     // Etappe 18: geprägte Sendeenden, Nachrichten mit Marke

static void kernel_refill(struct chan *c);

static void chan_free(struct chan *c) {
    bank_uncharge(&c->ch);
    if (c->prev != NULL) c->prev->next = c->next;
    else all = c->next;
    if (c->next != NULL) c->next->prev = c->prev;
    kfree(c);
}

static void chan_maybe_free(struct chan *c) {
    if (!c->rx_alive && !c->tx_alive) {
        chan_free(c);   // die Schlange ist leer: rx_release hat sie schon geleert
    }
}

static void rx_release(struct kobj *o) {
    struct chan *c = o->data;
    c->rx_alive = false;
    // Niemand kann die wartenden Nachrichten mehr abholen: ihre Handles sofort freigeben.
    // Erst die Schlange leeren, dann freigeben — ein put kann den Kanal selbst freigeben
    // (wenn eine Nachricht das letzte Sendeende dieses Kanals trug).
    struct cap_ref drop[QUEUE * MSG_HANDLES];
    uint32_t nd = 0;
    for (uint32_t k = 0; k < c->count; k++) {
        struct msg *m = &c->q[(c->head + k) % QUEUE];
        for (uint8_t i = 0; i < m->nh; i++) {
            drop[nd++] = m->h[i];
        }
    }
    c->count = 0;
    bool keep = c->tx_alive;    // lebt noch ein Sendeende, gibt tx_release den Kanal frei
    if (!keep) {
        chan_free(c);
    }
    for (uint32_t i = 0; i < nd; i++) {
        cap_ref_release(&drop[i]);
    }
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
    // Etappe 17: bezahlt aus der Bank des Anlegers — ist sie voll, gibt es ein leeres Handle (err.text)
    struct kobj *bank = bank_of(t);
    if (!bank_charge(&c->ch, bank, sizeof *c, &c->rx, &c->tx, NULL)) {
        ksnprintf(t->last_err, sizeof t->last_err, "chan.new: %s", bank_full_reason(bank, sizeof *c));
        kfree(c);
        *err = NULL;
        return CAP_HANDLE_NONE;
    }
    cap_handle h = cap_install(&t->caps, &c->rx, CAP_R_READ | CAP_R_TRANSFER);
    if (h == CAP_HANDLE_NONE) {
        bank_uncharge(&c->ch);
        kfree(c);
        *err = "chan.new: Handle-Tabelle ist voll";
        return CAP_HANDLE_NONE;
    }
    c->next = all;
    if (all != NULL) all->prev = c;
    all = c;
    t->last_err[0] = '\0';
    return h;
}

static bool is_rx_obj(const struct kobj *o) {
    return o->type == KOBJ_CHANNEL && o == &((struct chan *)o->data)->rx;
}

static bool is_rx(struct cap_entry *e) {
    return is_rx_obj(e->obj);
}

/* Wie viele wartende Nachrichten tragen diese Marke? */
static uint32_t badge_queued(const struct chan *c, uint64_t badge) {
    uint32_t n = 0;
    for (uint32_t k = 0; k < c->count; k++) {
        n += c->q[(c->head + k) % QUEUE].badge == badge;
    }
    return n;
}

const char *chan_send(struct vm_task *t, cap_handle h, uint64_t adr, uint64_t len, const cap_handle *hs,
                      uint8_t n, bool nowait, uint64_t *result) {
    struct cap_entry *e;
    const char *err = cap_lookup(&t->caps, h, CAP_R_WRITE, &e);
    if (err == CAP_ERR_REVOKED && nowait) {
        // Etappe 18: trysend auf ein widerrufenes Sendeende — niemand empfängt mehr (kein Abbruch).
        // Ein Dienst antwortet an Sendeenden seiner Auftraggeber; endet deren Job (Bank zerstört) oder
        // widerrufen sie es, während er die Antwort baut, darf das nicht ihn selbst abbrechen
        t->block = BLOCK_NONE;
        *result = (uint64_t)-1;
        return NULL;
    }
    if (err != NULL) {
        return err;
    }
    if (e->obj->type != KOBJ_CHANNEL || is_rx(e)) {
        return "chan.send: das ist kein Sendeende eines Kanals";
    }
    struct chan *c = e->obj->data;
    if (len > MSG_BYTES) return "chan.send: höchstens 1536 Bytes pro Nachricht";
    if (n > MSG_HANDLES) return "chan.send: höchstens 4 Handles pro Nachricht";
    if (!vm_mem_range(t, adr, len)) return "chan.send: Text liegt außerhalb des Programmspeichers";
    struct cap_entry *es[MSG_HANDLES];
    for (uint8_t i = 0; i < n; i++) {
        err = cap_lookup(&t->caps, hs[i], 0, &es[i]);
        if (err == CAP_ERR_REVOKED && nowait) {
            es[i] = NULL;       // Etappe 18 (trysend): reist als Grabstein mit, wie unterwegs widerrufen
            continue;
        }
        if (err != NULL) {
            return err;         // leer oder geschlossen: dieselbe Meldung wie überall
        }
        if ((es[i]->rights & CAP_R_TRANSFER) == 0) {
            return "chan.send: ein Handle darf nicht weitergegeben werden (Recht fehlt)";
        }
        if (is_rx_obj(es[i]->obj)) {
            return "chan.send: Empfangsenden reisen nicht in Nachrichten (nur per spawn)";
        }
    }
    if (!c->rx_alive) {
        t->block = BLOCK_NONE;
        *result = (uint64_t)-1;     // niemand empfängt mehr: kein Abbruch, der Absender entscheidet
        return NULL;
    }
    // Kontingent (Fund aus dem Test zu Etappe 20): pro Marke höchstens die halbe Schlange. Ein Dienst bekommt von vielen
    // über EINEN Kanal — wer flutet, nimmt sonst jeden frei werdenden Platz, und die anderen kommen nie
    // dran. Ohne Marke (und Kernel-Nachrichten) wie bisher.
    bool full = c->count == QUEUE || (e->badge != 0 && badge_queued(c, e->badge) >= QUEUE / 2);
    if (full && nowait) {
        // Etappe 18 (chan.trysend): nicht warten. Ein Dienst, der Antworten an Sendeenden schickt,
        // die ihm Fremde gegeben haben, darf nicht hängen bleiben, weil jemand seine Schlange nie leert
        t->block = BLOCK_NONE;
        *result = (uint64_t)-2;
        return NULL;
    }
    if (full) {
        t->block = BLOCK_SEND;      // Schlange voll: warten, bis der Empfänger abholt
        t->block_obj = e->obj;
        t->send_badge = e->badge;   // (für chan_wakeable: wartet er auf irgendeinen Platz oder auf einen seiner Marke?)
        return VM_WOULD_BLOCK;
    }
    t->block = BLOCK_NONE;
    struct msg *m = &c->q[(c->head + c->count) % QUEUE];
    m->len = (uint32_t)len;
    memcpy(m->data, t->mem + adr, len);
    m->nh = n;
    m->badge = e->badge;                // Etappe 18: die Marke des Handles, über das gesendet wird
    for (uint8_t i = 0; i < n; i++) {
        if (es[i] == NULL) {
            m->h[i] = (struct cap_ref){ 0 };
            continue;
        }
        cap_ref_from(&m->h[i], es[i]);  // unterwegs hält die Nachricht das Objekt am Leben
    }
    c->count++;
    c->sent++;
    st_badged += m->badge != 0;
    *result = 0;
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
    // recv(adr, max) -> Länge, -1 = Ende; Etappe 19: recv_for(adr, max, ms) -> ... oder -3 = Zeit um
    bool timed = op == 6 && n == 3;
    if ((op == 1 && n == 2) || timed) {
        if (!vm_mem_range(t, a[0], a[1])) return "recv: Ziel liegt außerhalb des Programmspeichers";
        if (timed && ((int64_t)a[2] < 0 || a[2] > 24ull * 3600 * 1000)) {
            return "recv_for: höchstens einen Tag, und nicht negativ";
        }
        if (c->count == 0) {
            if (!c->tx_alive) {
                t->block = BLOCK_NONE;
                // Etappe 18: danach gibt es keine "zuletzt empfangene" Nachricht mehr — badge und handles
                // sollen nicht die vorige melden (Test-Fund); ihre nicht abgeholten Handles bleiben bis
                // zum nächsten recv (wie bisher), take findet sie aber nicht mehr
                if (t->inbox_from == e->obj) {
                    t->inbox_from = NULL;
                    t->inbox_badge = 0;
                }
                *out = (uint64_t)-1;                // kein Sender mehr: Ende
                return NULL;
            }
            if (!timed) {
                t->block_until = 0;                 // ohne Zeitlimit
            } else if (t->block != BLOCK_RECV || t->block_obj != e->obj) {
                if (a[2] == 0) {
                    *out = (uint64_t)-3;            // nur nachsehen: nichts da
                    return NULL;
                }
                t->block_until = timer_now_us() + a[2] * 1000;     // erster Versuch: Frist festlegen
            } else if (timer_now_us() >= t->block_until) {
                t->block = BLOCK_NONE;              // Frist um, und noch immer nichts da
                *out = (uint64_t)-3;
                return NULL;
            }
            t->block = BLOCK_RECV;
            t->block_obj = e->obj;
            return VM_WOULD_BLOCK;
        }
        struct msg *m = &c->q[c->head];
        // Handles der vorigen Nachricht, die das Programm nicht mit take geholt hat, schließen —
        // sonst füllt ein Absender mit vielen Handles die Tabelle des Empfängers.
        for (uint8_t i = 0; i < t->inbox_n; i++) {
            if (t->inbox[i] != CAP_HANDLE_NONE) {
                (void)cap_drop(&t->caps, t->inbox[i]);
                t->inbox[i] = CAP_HANDLE_NONE;
            }
        }
        t->inbox_n = 0;
        t->inbox_badge = 0;
        t->block = BLOCK_NONE;
        if (cap_count(&t->caps) + m->nh > CAP_SLOTS) {
            *out = (uint64_t)-2;        // kein Platz: Nachricht bleibt in der Schlange
            return NULL;
        }
        uint64_t len = m->len < a[1] ? m->len : a[1];   // zu langes wird abgeschnitten
        memcpy(t->mem + a[0], m->data, len);
        // Handles in die eigene Tabelle übernehmen; "take(i)" gibt sie dem Programm
        t->inbox_n = m->nh;
        t->inbox_from = e->obj;
        t->inbox_badge = m->badge;
        uint32_t used = 0;      // Plätze dieser Nachricht: ein eben angelegter Grabstein bleibt stehen
        for (uint8_t i = 0; i < m->nh; i++) {
            // der Verweis der Nachricht geht an das neue Handle über (unterwegs widerrufen: Grabstein)
            t->inbox[i] = cap_install_ref(&t->caps, &m->h[i], used);
            used |= 1u << (t->inbox[i] & 0xFF);
        }
        c->head = (c->head + 1) % QUEUE;
        c->count--;
        c->received++;
        kernel_refill(c);
        *out = len;
        return NULL;
    }
    if (op == 3 && n == 0) {                        // pending() -> wartende Nachrichten
        *out = c->count + c->kcount;
        return NULL;
    }
    if (op == 4 && n == 0) {                        // handles() -> Handles in der zuletzt empfangenen
        *out = t->inbox_from == e->obj ? t->inbox_n : 0;
        return NULL;
    }
    if (op == 5 && n == 0) {                        // Etappe 18: badge() -> Marke der zuletzt empfangenen
        *out = t->inbox_from == e->obj ? t->inbox_badge : 0;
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
        if (t->inbox_from != e->obj || a[0] >= t->inbox_n || t->inbox[a[0]] == CAP_HANDLE_NONE) {
            return "take: so viele Handles hatte die letzte Nachricht nicht";
        }
        *out = t->inbox[a[0]];
        t->inbox[a[0]] = CAP_HANDLE_NONE;           // jedes nur einmal herausgeben
        return NULL;
    }
    if (op == 2 && n <= 1) {                        // sender() / sender(marke): neues Sendeende zu diesem Kanal
        uint64_t badge = n == 1 ? a[0] : 0;         // Etappe 18: nur wer das Empfangsende hat, prägt Marken
        bool was_alive = c->tx_alive;
        c->tx_alive = true;
        // Sendeenden erben das Weitergaberecht vom Empfangsende — nie mehr Rechte als man hat —
        // und seine Widerrufer: ein Sendeende ist nur eine andere Seite desselben Kanals
        // (sonst holte sich, wer ein geliehenes Empfangsende hat, ein unwiderrufliches Sendeende)
        *out = cap_install_like(&t->caps, &c->tx, CAP_R_WRITE | (e->rights & CAP_R_TRANSFER), e, badge);
        if (*out == CAP_HANDLE_NONE) {
            c->tx_alive = was_alive;
            return "Handle-Tabelle ist voll";
        }
        if (badge != 0) {
            st_minted++;
            if (st_minted <= 8) {               // nicht jedes Mal: ein Dienst prägt oft
                TRACE(TC_VM, "sender(rx, %lu): Sendeende mit dieser Marke geprägt", badge);
            }
        }
        return NULL;
    }
    return "Kanal kennt diese Operation nicht";
}

/* ===== Nachrichten vom Kernel (event.c): 8 Bytes Marke, keine Handles ======= */

bool chan_is_tx(const struct kobj *o) {
    return o->type == KOBJ_CHANNEL && o == &((const struct chan *)o->data)->tx;
}

/* Etappe 19 (Fund aus dem Test): ist h ein Sendeende des Kanals hinter dem Empfangsende rx? Ein Dienst,
   der Handles von Fremden aufbewahrt und hineinschreibt, muss erkennen können, ob man ihm seinen
   EIGENEN Kanal unterschiebt — sonst läse er später seine eigenen Lieferungen als Anfragen. */
const char *chan_owns(struct vm_task *t, cap_handle h, cap_handle rx, uint64_t *out) {
    struct cap_entry *r, *x;
    const char *err = cap_lookup(&t->caps, rx, CAP_R_READ, &r);
    if (err != NULL) {
        return err;
    }
    if (r->obj->type != KOBJ_CHANNEL || !is_rx(r)) {
        return "sends_to: das zweite Handle ist kein Empfangsende";
    }
    *out = 0;
    if (h == CAP_HANDLE_NONE) {
        return NULL;                                        // leer: gehört zu nichts
    }
    err = cap_lookup(&t->caps, h, 0, &x);
    if (err == CAP_ERR_REVOKED) {
        return NULL;                                        // widerrufen: ebenso
    }
    if (err != NULL) {
        return err;                                         // geschlossen oder gefälscht: Programmierfehler
    }
    *out = chan_same(x->obj, r->obj) && !is_rx(x);
    return NULL;
}

bool chan_same(const struct kobj *a, const struct kobj *b) {
    return a->type == KOBJ_CHANNEL && b->type == KOBJ_CHANNEL && a->data == b->data;
}

struct kobj *chan_tx_of(const struct kobj *end) {
    return &((struct chan *)end->data)->tx;
}

struct kobj *chan_rx_of(const struct kobj *end) {
    return &((struct chan *)end->data)->rx;
}

bool chan_carries(const struct kobj *rx, const struct kobj *o, uint32_t need) {
    const struct chan *c = rx->data;
    for (uint32_t k = 0; k < c->count; k++) {
        const struct msg *m = &c->q[(c->head + k) % QUEUE];
        for (uint8_t i = 0; i < m->nh; i++) {
            if (m->h[i].obj == o && (m->h[i].rights & need) == need) {
                return true;
            }
            // Etappe 16: eine Handle-Liste in der Nachricht trägt ihren Inhalt mit
            if (m->h[i].obj != NULL && m->h[i].obj->type == KOBJ_HLIST &&
                ((m->h[i].rights & CAP_R_READ) || need == 0) && hlist_carries(m->h[i].obj, o, need)) {
                return true;
            }
        }
    }
    return false;
}

bool chan_kernel_has(const struct kobj *tx, uint64_t tag) {
    const struct chan *c = tx->data;
    for (uint32_t k = 0; k < c->kcount; k++) {
        if (c->ktag[(c->khead + k) % KQUEUE] == tag) {
            return true;
        }
    }
    for (uint32_t k = 0; k < c->count; k++) {
        const struct msg *m = &c->q[(c->head + k) % QUEUE];
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) {
            v |= (uint64_t)m->data[i] << (8 * i);
        }
        // Nur ohne Marke: sonst könnte ein Auftraggeber mit 8 passenden Bytes die Meldung unterdrücken
        // (Etappe 19, Review-Fund) — Kernel-Nachrichten tragen nie eine Marke
        if (m->len == 8 && m->nh == 0 && m->badge == 0 && v == tag) {
            return true;
        }
    }
    return false;
}

struct bank_charge *chan_charge(struct kobj *o) {
    struct chan *c = o->data;
    return o == &c->rx ? &c->ch : NULL;     // ein Kanal, eine Abrechnung: am Empfangsende
}

bool chan_kernel_full(const struct kobj *tx) {
    const struct chan *c = tx->data;
    return c->kcount == KQUEUE;
}

bool chan_kernel_alive(const struct kobj *tx) {
    return ((const struct chan *)tx->data)->rx_alive;
}

/* Zurückgehaltene Kernel-Nachrichten in die Schlange nachrücken lassen, soweit Platz ist */
static void kernel_refill(struct chan *c) {
    while (c->count < QUEUE && c->kcount > 0) {
        uint64_t tag = c->ktag[c->khead];
        c->khead = (c->khead + 1) % KQUEUE;
        c->kcount--;
        struct msg *m = &c->q[(c->head + c->count) % QUEUE];
        m->len = 8;
        for (int i = 0; i < 8; i++) {
            m->data[i] = (uint8_t)(tag >> (8 * i));
        }
        m->nh = 0;
        m->badge = 0;           // Kernel-Nachrichten tragen keine Marke
        c->count++;
        c->sent++;
    }
}

int chan_kernel_send(struct kobj *tx, uint64_t tag) {
    struct chan *c = tx->data;
    if (!c->rx_alive) {
        return -1;
    }
    if (c->kcount == KQUEUE) {
        return 1;           // dieser Kanal holt seit Langem nichts ab: verwerfen (trifft nur ihn)
    }
    c->ktag[(c->khead + c->kcount) % KQUEUE] = tag;
    c->kcount++;
    kernel_refill(c);       // hinten anstellen, damit die Reihenfolge erhalten bleibt
    return 0;
}

void chan_badge_stats(uint64_t *minted, uint64_t *badged) {
    *minted = st_minted;
    *badged = st_badged;
}

bool chan_wakeable(struct vm_task *t) {
    if (t->block != BLOCK_SEND && t->block != BLOCK_RECV) {
        return false;
    }
    struct chan *c = t->block_obj->data;
    if (t->block == BLOCK_RECV) {
        // Etappe 19: recv_for wacht auch auf, wenn seine Frist um ist (block_until 0 = ohne Frist)
        return c->count > 0 || !c->tx_alive || (t->block_until != 0 && timer_now_us() >= t->block_until);
    }
    return !c->rx_alive ||
           (c->count < QUEUE && (t->send_badge == 0 || badge_queued(c, t->send_badge) < QUEUE / 2));
}

uint32_t chan_revoke_sweep(const struct cap_cut *w, struct cap_drops *d) {
    uint32_t n = 0;
    for (struct chan *c = all; c != NULL; c = c->next) {
        for (uint32_t k = 0; k < c->count; k++) {
            struct msg *m = &c->q[(c->head + k) % QUEUE];
            for (uint8_t i = 0; i < m->nh; i++) {
                n += cap_ref_cut(&m->h[i], w, d);   // Platz bleibt: take(i) liefert dann einen Grabstein
            }
        }
    }
    return n;
}

/* ===== Etappe 15: Kanäle sichern und laden (ckpt.c) ========================= */

static uint32_t nsaved;

void chan_ckpt_collect(struct ckpt_w *w) {
    uint32_t i = 0;
    for (struct chan *c = all; c != NULL; c = c->next) {
        c->ckpt_idx = i++;
        ckpt_collect(w, &c->rx);
        ckpt_collect(w, &c->tx);
        for (uint32_t k = 0; k < c->count; k++) {
            const struct msg *m = &c->q[(c->head + k) % QUEUE];
            for (uint8_t h = 0; h < m->nh; h++) {
                ckpt_collect_ref(w, &m->h[h]);
            }
        }
    }
    nsaved = i;
}

uint32_t chan_ckpt_count(void) {
    return nsaved;
}

bool chan_ckpt_ident(const struct kobj *o, uint32_t *idx, bool *rx) {
    const struct chan *c = o->data;
    *idx = c->ckpt_idx;
    *rx = o == &c->rx;
    return c->ckpt_idx < nsaved;
}

void chan_ckpt_save(struct ckpt_w *w) {
    for (struct chan *c = all; c != NULL; c = c->next) {
        ckpt_w32(w, c->count);
        for (uint32_t k = 0; k < c->count; k++) {
            const struct msg *m = &c->q[(c->head + k) % QUEUE];
            ckpt_w32(w, m->len);
            ckpt_wbytes(w, m->data, m->len);
            ckpt_w8(w, m->nh);
            for (uint8_t h = 0; h < m->nh; h++) {
                ckpt_wref(w, &m->h[h]);
            }
            ckpt_w64(w, m->badge);
        }
        ckpt_w32(w, c->kcount);
        for (uint32_t k = 0; k < c->kcount; k++) {
            ckpt_w64(w, c->ktag[(c->khead + k) % KQUEUE]);
        }
        ckpt_w8(w, c->rx_alive);
        ckpt_w8(w, c->tx_alive);
        ckpt_w64(w, c->sent);
        ckpt_w64(w, c->received);
    }
}

static struct chan **loading;
static uint32_t nloading;

void chan_ckpt_begin(struct ckpt_r *r, uint32_t n) {
    nloading = 0;
    loading = kzalloc(sizeof(struct chan *) * (n ? n : 1));
    if (loading == NULL) {
        ckpt_fail(r, "kein Speicher für Kanäle");
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        struct chan *c = kzalloc(sizeof *c);
        if (c == NULL) {
            ckpt_fail(r, "kein Speicher für Kanäle");
            return;
        }
        c->rx = (struct kobj){ .type = KOBJ_CHANNEL, .name = "Kanal (Empfang)", .release = rx_release, .data = c };
        c->tx = (struct kobj){ .type = KOBJ_CHANNEL, .name = "Kanal (Senden)", .release = tx_release, .data = c };
        c->next = all;
        if (all != NULL) all->prev = c;
        all = c;
        loading[nloading++] = c;
    }
}

struct kobj *chan_ckpt_obj(struct ckpt_r *r, uint32_t idx, bool rx) {
    if (loading == NULL || idx >= nloading) {
        ckpt_fail(r, "Kanal außerhalb");
        return NULL;
    }
    return rx ? &loading[idx]->rx : &loading[idx]->tx;
}

void chan_ckpt_load(struct ckpt_r *r) {
    for (uint32_t i = 0; i < nloading && !ckpt_failed(r); i++) {
        struct chan *c = loading[i];
        uint32_t count = ckpt_r32(r);
        if (count > QUEUE) {
            ckpt_fail(r, "Kanal: zu viele Nachrichten");
            break;
        }
        for (uint32_t k = 0; k < count && !ckpt_failed(r); k++) {
            struct msg *m = &c->q[k];
            m->len = ckpt_r32(r);
            if (m->len > MSG_BYTES) {
                ckpt_fail(r, "Nachricht zu lang");
                break;
            }
            ckpt_rbytes(r, m->data, m->len);
            m->nh = ckpt_r8(r);
            if (m->nh > MSG_HANDLES) {
                ckpt_fail(r, "Nachricht mit zu vielen Handles");
                break;
            }
            for (uint8_t h = 0; h < m->nh; h++) {
                ckpt_rref(r, &m->h[h]);
                if (m->h[h].obj != NULL && is_rx_obj(m->h[h].obj)) {
                    ckpt_fail(r, "Empfangsende in einer Nachricht");   // darf nie mitreisen (keine Kreise)
                }
            }
            m->badge = ckpt_r64(r);
            c->count = k + 1;
        }
        uint32_t kcount = ckpt_r32(r);
        if (kcount > KQUEUE) {
            ckpt_fail(r, "Kanal: zu viele Kernel-Nachrichten");
            break;
        }
        for (uint32_t k = 0; k < kcount; k++) {
            c->ktag[k] = ckpt_r64(r);
        }
        c->kcount = kcount;
        c->rx_alive = ckpt_r8(r);
        c->tx_alive = ckpt_r8(r);
        c->sent = ckpt_r64(r);
        c->received = ckpt_r64(r);
    }
}

/* Laden gescheitert: die neuen Kanäle geben sich nicht mehr selbst frei (chan_ckpt_end tut es) */
void chan_ckpt_disarm(void) {
    for (uint32_t i = 0; loading != NULL && i < nloading; i++) {
        loading[i]->rx.release = NULL;
        loading[i]->tx.release = NULL;
    }
}

void chan_ckpt_release_messages(void) {
    for (uint32_t i = 0; loading != NULL && i < nloading; i++) {
        struct chan *c = loading[i];
        for (uint32_t k = 0; k < c->count; k++) {
            for (uint8_t h = 0; h < c->q[k].nh; h++) {
                cap_ref_release(&c->q[k].h[h]);
            }
        }
        c->count = 0;
    }
}

void chan_ckpt_end(bool ok) {
    if (!ok) {
        for (uint32_t i = 0; loading != NULL && i < nloading; i++) {
            chan_free(loading[i]);
        }
    }
    kfree(loading);
    loading = NULL;
    nloading = 0;
}
