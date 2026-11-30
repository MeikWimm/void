#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Etappe 19: die Netzkarte als Capability-Objekt.
 *
 * Wer ein Handle auf die Netzkarte hat, kann Ethernet-Rahmen senden (Schreibrecht) und empfangene
 * abholen (Leserecht) — sonst nichts. Keine IP-Adresse, keine Ports, keine Sockets im Kernel: das
 * alles ist ein Programm (programs/netz.vl), und nur DAS hat die Netzkarte. Alle anderen bekommen
 * von ihm Zugänge und Ports — als Handles mit Marken, wie die Schubladen der Ablage.
 *
 *   op 0  mac()                 -> MAC-Adresse als Zahl (48 Bit, erstes Byte oben); kein Recht nötig
 *   op 1  recv(adr, max)        -> kopierte Bytes des ältesten empfangenen Rahmens (höchstens max, Rest
 *                                  abgeschnitten — wer 1514 Bytes Platz hat, verliert nie etwas);
 *                                  0 = keiner da; max < 14: Abbruch. Wartet nie.               (lesen)
 *   op 2  send(adr, len)        -> 0 unterwegs, -1 Länge ungültig (14..1514), -2 alle Sendepuffer
 *                                  belegt. Wartet nie.                                           (schreiben)
 *   op 3  count(i)              -> Zähler: 0 empfangen, 1 gesendet, 2 abgewiesen (voll), 3 kaputt
 *                                  empfangen, 4 Interrupts; sonst -1                             (lesen)
 *   notify(netzkarte, tx, marke) (ev.bind, Leserecht): liegen Rahmen bereit, schickt der Kernel eine
 *                                  Nachricht mit der Marke an tx — aber nur eine: erst wenn sie
 *                                  abgeholt ist und wieder Rahmen da sind, kommt die nächste.
 *                                  Neues notify ersetzt die alte Bindung.
 *
 * Ohne Gerät gibt es das Objekt trotzdem (für eine Sicherung, die auf einem Rechner mit Karte
 * entstand): mac() 0, recv() 0, send() -1. Verteilt wird es dann nicht.
 */

struct kobj *kobj_nic(void);            // NULL: keine Netzkarte
struct kobj *nic_object(void);          // das Objekt, auch ohne Gerät (Sicherung)

const char *nic_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                     uint64_t *out);

/* notify (event.c): Bindung übernehmen (die Verweise in ref gehen über) */
void        nic_bind(struct vm_task *t, struct cap_ref *ref, uint64_t tag);
/* Vom Scheduler bei jeder Runde: Rahmen da und niemand benachrichtigt? Dann jetzt. */
void        nic_tick(void);
bool        nic_event_due(void);        // würde nic_tick jetzt eine Nachricht schicken? (nicht schlafen)
bool        nic_external(const struct kobj *rx);    // ist dieser Kanal an die Netzkarte gebunden?
uint32_t    nic_revoke_sweep(const struct cap_cut *w, struct cap_drops *d);

struct nic_info {
    bool     bound;                     // hört jemand zu?
    int      owner;                     // Task, der gebunden hat
    uint64_t events;                    // so viele Nachrichten hat der Kernel geschickt
};
const struct nic_info *nic_info(void);

/* Etappe 15: die Bindung sichern und laden (wie die Strg+C-Bindung) */
struct ckpt_w;
struct ckpt_r;
void nic_ckpt_collect(struct ckpt_w *w);
void nic_ckpt_save(struct ckpt_w *w);
void nic_ckpt_load(struct ckpt_r *r);
void nic_ckpt_end(bool ok);
