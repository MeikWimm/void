#include "serial.h"
#include "io.h"

/*
 * Treiber für den UART 16550 an COM1.
 *
 * Der Chip hat 8 Register ab der Basisadresse 0x3F8:
 *   +0  Daten (bzw. Divisor low, wenn DLAB=1)
 *   +1  Interrupt Enable (bzw. Divisor high, wenn DLAB=1)
 *   +2  FIFO-Steuerung
 *   +3  Line Control (Datenformat, Bit 7 = DLAB)
 *   +4  Modem Control
 *   +5  Line Status (Bit 5 = Sendepuffer leer)
 */

#define COM1 0x3F8

static bool serial_ok;

bool serial_init(void) {
    outb(COM1 + 1, 0x00);   // Interrupts aus — wir pollen
    outb(COM1 + 3, 0x80);   // DLAB an: die nächsten zwei Bytes sind der Divisor
    outb(COM1 + 0, 0x01);   // Divisor 1 => 115200 Baud
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);   // 8 Datenbits, keine Parität, 1 Stoppbit (8N1)
    outb(COM1 + 2, 0xC7);   // FIFO an, leeren, 14-Byte-Schwelle
    outb(COM1 + 4, 0x1E);   // Loopback-Modus für Selbsttest

    outb(COM1 + 0, 0xAE);   // Testbyte senden ...
    if (inb(COM1 + 0) != 0xAE) {   // ... und es muss zurückkommen
        serial_ok = false;
        return false;
    }

    outb(COM1 + 4, 0x0F);   // Normalbetrieb
    serial_ok = true;
    return true;
}

void serial_putc(char c) {
    if (!serial_ok) {
        return;
    }
    if (c == '\n') {
        serial_putc('\r');  // Terminals erwarten CR+LF
    }
    while ((inb(COM1 + 5) & 0x20) == 0) {
        // warten, bis der Sendepuffer frei ist
    }
    outb(COM1, (uint8_t)c);
}

void serial_puts(const char *s) {
    while (*s) {
        serial_putc(*s++);
    }
}

int serial_poll(void) {
    if (!serial_ok || (inb(COM1 + 5) & 0x01) == 0) {   // Bit 0: Daten empfangen
        return -1;
    }
    return inb(COM1);
}
