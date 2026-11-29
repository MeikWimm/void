#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pci.h"

/*
 * virtio-blk: eine Platte, wie QEMU (und KVM, Firecracker, Cloud-Hypervisoren) sie anbieten.
 *
 * virtio ist ein Standard (OASIS, Version 1.x) für Geräte, die gar nicht erst so tun, als wären
 * sie echte Hardware. Statt Register für Spuren und Köpfe gibt es eine VIRTQUEUE im RAM: drei
 * kleine Tabellen, die Treiber und Gerät gemeinsam benutzen.
 *
 *   Deskriptoren   "hier liegen n Bytes, das Gerät darf sie lesen / beschreiben" (+ nächster)
 *   avail-Ring     Treiber -> Gerät: "diese Ketten sind neue Aufträge"
 *   used-Ring      Gerät -> Treiber: "diese Ketten sind fertig"
 *
 * Ein Auftrag ist eine Kette aus drei Deskriptoren: Kopf (lesen/schreiben, Sektor), Daten,
 * Statusbyte. Danach eine Zahl in das Notify-Register — die einzige "Port"-Operation. Das Gerät
 * holt sich alles per DMA, legt das Ergebnis in den used-Ring und meldet sich per MSI-X.
 *
 * Mehrere Aufträge dürfen gleichzeitig unterwegs sein: BLK_SLOTS Plätze, jeder mit eigenem
 * 4-KiB-Puffer (so landet nie DMA im Speicher eines Programms — das könnte inzwischen beendet sein).
 */

#define BLK_MAX          4      // so viele Platten
#define BLK_SLOTS        8      // Aufträge gleichzeitig (pro Platte)
#define BLK_SLOT_SECTORS 8      // Sektoren pro Auftrag (8 × 512 = 4 KiB)
#define BLK_SECTOR       512
#define BLK_WAITERS      32     // so viele dürfen auf einen freien Platz warten (es gibt höchstens 16 Tasks)

struct blk_dev;

struct blk_stats {
    uint64_t reads, writes, flushes, sectors_read, sectors_written, errors;
    uint64_t irqs, completions, slot_waits;
    uint32_t max_inflight;
};

void            blk_init(void);                 // alle virtio-blk-Geräte auf dem PCI-Bus in Betrieb nehmen
uint32_t        blk_count(void);
struct blk_dev *blk_get(uint32_t i);
uint64_t        blk_sectors(const struct blk_dev *d);
bool            blk_readonly(const struct blk_dev *d);
bool            blk_has_flush(const struct blk_dev *d);
bool            blk_uses_msix(const struct blk_dev *d);
const struct pci_device *blk_pci(const struct blk_dev *d);
const struct blk_stats  *blk_stats(const struct blk_dev *d);
const char     *blk_init_error(void);           // warum ein gefundenes Gerät nicht in Betrieb ging (sonst NULL)
uint32_t        blk_queue_size(const struct blk_dev *d);

/* ---- Asynchron (für Programme: der Task schläft, bis der Auftrag fertig ist) ---- */
/* Auftrag abschicken; -1 = alle Plätze belegt. write: data wird in den Platz kopiert. */
int      blk_submit(struct blk_dev *d, bool write, uint64_t sector, uint32_t n, const void *data, void *owner);
bool     blk_done(struct blk_dev *d, int slot);         // fertig? (sieht dabei selbst im used-Ring nach)
bool     blk_slot_available(struct blk_dev *d, const void *owner);  // Platz frei und owner ist dran?
/* Ergebnis abholen und Platz freigeben: true = ok. read: n Sektoren nach out kopiert. */
bool     blk_finish(struct blk_dev *d, int slot, void *out, uint32_t n);
/* Der Besitzer ist weg (Task beendet): fertige Plätze sofort frei, laufende beim Eintreffen. */
void     blk_forget(void *owner);
void     blk_poll(struct blk_dev *d);                   // used-Ring abarbeiten (Interrupt oder Abfrage)

/* ---- Synchron (für den Kernel selbst, z. B. Etappe 15): wartet aktiv, geht auch ohne Interrupts ---- */
bool     blk_rw_sync(struct blk_dev *d, bool write, uint64_t sector, uint32_t n, void *buf);
bool     blk_flush_sync(struct blk_dev *d);
