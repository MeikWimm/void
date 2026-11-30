#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cap.h"
#include "vm.h"

/*
 * Etappe 20: der Zeiger — eine Maus, wie QEMU sie als virtio-tablet anbietet.
 *
 * Ein "Tablet" meldet ABSOLUTE Koordinaten: der Zeiger steht da, wo die echte Maus über dem
 * QEMU-Fenster steht — QEMU muss die Maus nicht einfangen. Das Gerät ist virtio-input: eine
 * Virtqueue mit kleinen Ereignissen wie bei Linux' evdev (Typ, Code, Wert): EV_ABS (x, y),
 * EV_KEY (Tasten), EV_REL (Rad), und EV_SYN = "das gehört zusammen".
 *
 * Der Kernel macht daraus Zeiger-Ereignisse in Bildschirm-Koordinaten und hält bis zu 32 davon;
 * reine Bewegungen fasst er zusammen (nur die letzte Position zählt), Tastenwechsel nie.
 *
 *   op 0  recv(adr, max)   ältestes Ereignis als 4 × 8 Bytes: x, y, Tasten (Bit 0 links, 1 rechts,
 *                          2 Mitte), Rad (+/-) -> 32, oder 0 = keins da. max < 32: Abbruch.    (lesen)
 *   op 1  present()        1: es gibt ein Gerät, 0: nicht (das Objekt aus einer Sicherung)
 *   notify(zeiger, tx, marke): es gibt Ereignisse (eine Nachricht, bis sie abgeholt ist — event.h)
 *
 * Nur der Fenster-Dienst hat den Zeiger. Er entscheidet, welches Fenster einen Klick bekommt.
 */

#define MOUSE_EVENT_BYTES 32

void         mouse_init(void);          // nach pci_init und gfx_init
struct kobj *kobj_mouse(void);          // NULL: kein Gerät
struct kobj *mouse_object(void);        // das Objekt, auch ohne Gerät (Sicherung)
const char  *mouse_call(struct vm_task *t, struct cap_entry *e, uint8_t op, const uint64_t *a, uint8_t n,
                        uint64_t *out);
const char  *mouse_init_error(void);

struct mouse_stats {
    uint64_t raw, events, merged, dropped, irqs;
    int32_t  x, y;
    uint32_t buttons;
    bool     present, msix;
    int32_t  abs_max_x, abs_max_y;
};
const struct mouse_stats *mouse_stats(void);
