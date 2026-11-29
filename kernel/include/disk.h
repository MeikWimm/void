#pragma once
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Etappe 14: die Platte als Capability-Objekt.
 *
 * Es gibt keinen Pfad "/dev/vda" und keine Gerätedatei mit Zugriffsrechten: wer ein Platten-
 * Handle hat, kann genau die Sektoren lesen (Recht "lesen") und schreiben ("schreiben"), die
 * dieses Handle zeigt. slice(h, erster, anzahl) macht daraus ein neues Handle, das nur einen
 * AUSSCHNITT zeigt — Sektor 0 des Ausschnitts ist Sektor `erster` des alten. Wer einen Ausschnitt
 * bekommt, kann nicht hinaus: so verteilt man eine Platte an mehrere Programme, ohne Dateisystem
 * und ohne dass der Kernel wissen müsste, wem was gehört. Ausschnitte behalten Rechte und
 * Widerrufer des Handles, aus dem sie entstanden sind (wie sender() bei Kanälen).
 *
 *   op 0  size()                  -> Sektoren in diesem Ausschnitt (kein Recht nötig)
 *   op 1  read(sektor, adr, n)    -> gelesene Sektoren (höchstens 8 = 4 KiB pro Aufruf),
 *                                    -1 = Sektor liegt außerhalb, -2 = Gerätefehler    (lesen)
 *   op 2  write(sektor, adr, n)   -> geschriebene Sektoren, -1, -2 wie oben           (schreiben)
 *   op 3  flush()                 -> 0; der Schreibcache des Geräts ist geleert (-2 = Fehler) (schreiben)
 *   callh 0  slice(erster, anzahl) -> Handle auf den Ausschnitt
 *
 * Der Task schläft, solange das Gerät arbeitet; andere laufen weiter.
 */

#define DISK_SECTOR 512

struct blk_dev;

void          disk_init(void);                  // nach blk_init: ein Objekt pro Platte
struct kobj  *kobj_disk(uint32_t i);            // NULL: so viele Platten gibt es nicht
uint32_t      disk_views(void);                 // lebende Ausschnitte (für Schritt-Modus und Tests)

const char *disk_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                      uint64_t *out);
const char *disk_callh(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                       cap_handle *out);
bool        disk_wakeable(const struct vm_task *t);     // BLOCK_DISK: ist der Auftrag fertig / ein Platz frei?

/* Etappe 15: Programme bekommen nur einen Ausschnitt (der Rest gehört den Sicherungen) */
void          disk_set_user(uint64_t first, uint64_t count);
struct kobj  *kobj_disk_user(void);             // der Ausschnitt für Programme (ohne Sicherungen: die ganze Platte)
struct kobj  *kobj_disk_demo(void);             // eigener kleiner Ausschnitt für die Vorführung beim Start
void          disk_ckpt_info(const struct kobj *o, uint8_t *kind, uint32_t *dev, uint64_t *first, uint64_t *count);
struct kobj  *disk_ckpt_make(uint8_t kind, uint32_t dev, uint64_t first, uint64_t count);
uint32_t      disk_dev_index(const void *d);
void         *disk_dev_by_index(uint32_t i);

/* Für den Schritt-Modus: Ausschnitt eines Platten-Objekts */
void        disk_view_info(const struct kobj *o, uint64_t *first, uint64_t *count, uint32_t *dev);
