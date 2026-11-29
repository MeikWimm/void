#include "input.h"
#include "event.h"
#include "keyboard.h"
#include "serial.h"

/*
 * Alle Eingaben (Tastatur-Puffer aus dem Interrupt, Terminal über die serielle
 * Schnittstelle) landen hier in einem Ring, als ganze Unicode-Zeichen.
 *
 * Etappe 12: input_poll() holt regelmäßig alles ab — auch wenn gerade niemand
 * liest. Nur so sieht der Kernel Strg+C, während ein Programm in einer
 * Endlosschleife hängt. Hört jemand auf die Unterbrechung (notify), wird
 * Strg+C (Zeichen 3) zur Nachricht an ihn und kommt nicht in den Ring.
 */

#define RING 128
static int32_t ring[RING];
static uint32_t head, tail;     // frei laufend; head - tail = belegt
static uint64_t dropped;

static uint32_t cp;             // UTF-8-Dekoder für das Terminal
static int      left;

static void put(int32_t c) {
    if (c == 3 && event_interrupt()) {
        return;                 // Strg+C ging als Nachricht an den, der zuhört
    }
    if (head - tail >= RING) {
        dropped++;              // niemand liest, und es wurde viel getippt
        return;
    }
    ring[head++ % RING] = c;
}

static void serial_byte(int b) {
    if (b == '\r') {
        b = '\n';               // Enter im Terminal
    } else if (b == 0x7F) {
        b = '\b';               // Rücktaste im Terminal
    }
    if (b < 0x80) {
        left = 0;
        put(b);
    } else if ((b & 0xC0) == 0x80) {
        if (left > 0) {
            cp = (cp << 6) | (b & 0x3F);
            if (--left == 0) {
                put((int32_t)cp);
            }
        }
    } else if ((b & 0xE0) == 0xC0) {
        cp = b & 0x1F; left = 1;
    } else if ((b & 0xF0) == 0xE0) {
        cp = b & 0x0F; left = 2;
    } else if ((b & 0xF8) == 0xF0) {
        cp = b & 0x07; left = 3;
    }
}

void input_poll(void) {
    for (int32_t c; (c = keyboard_getc()) >= 0;) {
        put(c);
    }
    for (int b; (b = serial_poll()) >= 0;) {
        serial_byte(b);
    }
}

bool input_available(void) {
    input_poll();
    return head != tail;
}

int32_t input_getc(void) {
    if (!input_available()) {
        return -1;
    }
    return ring[tail++ % RING];
}
