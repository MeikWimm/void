#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Ereignisse als Nachrichten (Etappe 12).
 *
 * Ein Programm, das auf mehrere Dinge zugleich warten will (Ende eines Tasks,
 * Strg+C), bindet jede Quelle mit notify(quelle, sendeende, marke) an einen
 * eigenen Kanal. Tritt das Ereignis ein, schickt der KERNEL eine Nachricht mit
 * der Marke (8 Bytes, little-endian, keine Handles) — und das Programm wartet
 * mit einem einzigen recv auf alles. Quellen:
 *
 *   Task           einmal, wenn er endet (ist er schon zu Ende: sofort)
 *   Unterbrechung  bei jedem Strg+C (nur wer ein Handle darauf hat: die Shell)
 *   Netzkarte      Etappe 19: wenn Rahmen bereitliegen (nic.h) — eine Nachricht, bis sie abgeholt ist
 *
 * Pro Quelle gibt es höchstens eine Bindung; neues notify ersetzt die alte
 * (bei einem Task braucht notify deshalb das Schreibrecht, wie kill).
 * Ist die Schlange des Kanals voll, hält der KANAL bis zu 32 Kernel-Nachrichten
 * zurück; darüber hinaus werden sie verworfen — das trifft nur diesen Kanal,
 * nie die Ereignisse anderer Programme.
 */

struct kobj *kobj_interrupt(void);

/*
 * Etappe 20: Geräte, die "es gibt etwas abzuholen" melden — Netzkarte (Rahmen), Zeiger (Maus),
 * Bildschirm ("neu zeichnen" nach dem Laden). Alle gleich: eine Bindung pro Quelle (notify ersetzt
 * sie), und nur EINE Nachricht unterwegs — der Zuhörer holt alles ab, bis nichts mehr da ist; kommt
 * danach Neues, gibt es die nächste. Die Quellen stehen fest in event.c (EVENT_SOURCES); jede
 * definiert ihr struct ev_source selbst.
 */
struct ev_source {
    enum kobj_type type;                // zu welchem Objekttyp (notify(quelle, ...))
    const char    *what;                // für den Trace: was gemeldet wird
    bool         (*ready)(void);        // gibt es gerade etwas zu melden?
    void         (*posted)(void);       // (oder NULL) nach dem Melden — z. B. ein einmaliges Ereignis löschen
    struct cap_ref bind;                // Sendeende + Widerrufer von Quelle und Sendeende
    uint64_t       tag;
    int            owner;               // Task, der gebunden hat
    uint64_t       events;              // so viele Nachrichten hat der Kernel geschickt
    struct cap_ref pending_ref;         // beim Laden einer Sicherung, bis die Welt steht
    uint64_t       pending_tag;
    int            pending_owner;
};
bool event_source_bound(struct ev_source *s);   // gebunden und der Empfänger lebt? (löst sonst)
void event_tick(void);                          // vom Scheduler: allen Quellen mit Neuem eine Nachricht
bool event_due(void);                           // würde event_tick jetzt etwas schicken? (dann nicht schlafen)

/* notify: Quelle h (Leserecht; ein Task zusätzlich Schreibrecht) an Sendeende tx (Schreibrecht) binden. */
const char *event_bind(struct vm_task *t, cap_handle h, cap_handle tx, uint64_t tag);

/* Nachricht an tx schicken; übernimmt den Verweis auf tx. */
void event_post(struct kobj *tx, uint64_t tag);

/* Etappe 13: Bindung (Sendeende + Widerrufer) benachrichtigen und auflösen. */
void event_post_ref(struct cap_ref *r, uint64_t tag);
/* Bindungen abschneiden, die an Widerrufer w hängen. */
uint32_t event_revoke_sweep(const struct cap_cut *w, struct cap_drops *d);

/* Strg+C: an die Bindung schicken. false = niemand hört zu, oder der Zuhörer wartet gerade nicht
   auf seinen Kanal (er tippt oder läuft) — dann ist es ein normales Zeichen (3). */
bool event_interrupt(void);

/* Kann der Kanal hinter diesem Empfangsende von außen geweckt werden (Strg+C)? */
bool event_external(const struct kobj *rx);

struct event_stats {
    uint64_t posted, delivered, dropped, interrupts;
    bool     listening;         // hört gerade jemand auf Strg+C?
};
const struct event_stats *event_stats(void);

/* Etappe 15: sichern und laden (ckpt.h) */
struct ckpt_w;
struct ckpt_r;
void event_ckpt_collect(struct ckpt_w *w);
void event_ckpt_save(struct ckpt_w *w);
void event_ckpt_load(struct ckpt_r *r);
void event_ckpt_end(bool ok);
