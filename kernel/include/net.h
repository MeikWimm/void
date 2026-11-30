#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pci.h"

/*
 * virtio-net: eine Netzkarte, wie QEMU sie anbietet (Etappe 19).
 *
 * Der Treiber kann genau zwei Dinge: einen Ethernet-Rahmen abschicken und einen empfangenen
 * Rahmen abholen. Was in den Rahmen steht — ARP, IP, UDP, Ping —, weiß er nicht und will er nicht
 * wissen: das macht ein ganz normales Programm (programs/netz.vl). "Treiber im Kernel, Protokoll
 * als Programm."
 *
 * Zwei Virtqueues (wie bei virtio-blk, virtio.h):
 *
 *   0 Empfang   der Treiber legt NET_RXQ leere Puffer à 2 KiB hinein; das Gerät füllt einen pro
 *               Rahmen und gibt ihn über den used-Ring zurück. net_recv() kopiert ihn heraus und
 *               legt den Puffer gleich wieder hinein. Sind alle voll, verwirft das GERÄT neue Rahmen
 *               (Ethernet darf verlieren — wer zuverlässig will, wiederholt; das tut ping auch).
 *   1 Senden    NET_TXQ Puffer; net_send() kopiert den Rahmen hinein und stößt das Gerät an.
 *               Alle unterwegs: -2 (nie warten).
 *
 * Vor jedem Rahmen liegen 12 Bytes virtio-Kopf (Prüfsummen-Abladen, Segmentierung) — wir
 * handeln nichts davon aus, der Kopf ist beim Senden 0 und wird beim Empfangen übersprungen.
 */

#define NET_FRAME_MIN 14        // Ziel-MAC, Quell-MAC, Typ
#define NET_FRAME_MAX 1514      // Ethernet ohne VLAN: 14 Kopf + 1500 Nutzlast (die MTU)
#define NET_RXQ       32        // Empfangspuffer
#define NET_TXQ       16        // Sendepuffer

struct net_stats {
    uint64_t rx_frames, rx_bytes, rx_bad, tx_frames, tx_bytes, tx_full, tx_bad;
    uint64_t irqs, kicks;
};

void        net_init(void);             // die erste virtio-net-Karte am PCI-Bus in Betrieb nehmen
bool        net_present(void);
const char *net_init_error(void);       // warum eine gefundene Karte nicht in Betrieb ging (sonst NULL)
const uint8_t *net_mac(void);           // 6 Bytes
bool        net_uses_msix(void);
const struct pci_device *net_pci(void);
uint16_t    net_rx_size(void);          // so viele Einträge hat die Empfangs-Virtqueue
uint16_t    net_tx_size(void);
uint32_t    net_tx_inflight(void);      // Rahmen, die das Gerät noch nicht abgeschickt hat
const struct net_stats *net_stats(void);

/* Ältesten empfangenen Rahmen nach out kopieren (höchstens max Bytes, Rest abgeschnitten).
   Rückgabe: kopierte Bytes, 0 = keiner da. Wartet nie. */
uint32_t    net_recv(void *out, uint32_t max);
/* Rahmen abschicken (14..1514 Bytes; kürzere als 60 füllt der Treiber mit Nullen auf).
   0 = unterwegs, -1 = Länge ungültig oder keine Karte, -2 = alle Sendepuffer belegt. */
int         net_send(const void *data, uint32_t len);
bool        net_pending(void);          // liegt ein empfangener Rahmen bereit?
