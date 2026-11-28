#include "serial.h"
#include "io.h"

/*
 * Treiber für den UART 16550 (serielle Schnittstelle).
 *
 * Der Chip hat 8 Register ab einer Basisadresse (COM1 = 0x3F8, COM2 = 0x2F8):
 *   +0  Daten (bzw. Divisor low, wenn DLAB=1)
 *   +1  Interrupt Enable (bzw. Divisor high, wenn DLAB=1)
 *   +2  FIFO-Steuerung
 *   +3  Line Control (Datenformat, Bit 7 = DLAB)
 *   +4  Modem Control
 *   +5  Line Status (Bit 0 = Daten empfangen, Bit 5 = Sendepuffer leer)
 *
 * COM1 ist die Konsole (QEMU: -serial stdio). COM2 benutzt nur der
 * Trace-Export (explain.c) — tools/trace.py hängt dort eine Datei an.
 */

#define COM1 0x3F8
#define COM2 0x2F8

static bool com1_ok, com2_ok;

static bool uart_init(uint16_t port) {
    outb(port + 1, 0x00);   // Interrupts aus — wir pollen
    outb(port + 3, 0x80);   // DLAB an: die nächsten zwei Bytes sind der Divisor
    outb(port + 0, 0x01);   // Divisor 1 => 115200 Baud
    outb(port + 1, 0x00);
    outb(port + 3, 0x03);   // 8 Datenbits, keine Parität, 1 Stoppbit (8N1)
    outb(port + 2, 0xC7);   // FIFO an, leeren, 14-Byte-Schwelle
    outb(port + 4, 0x1E);   // Loopback-Modus für Selbsttest

    outb(port + 0, 0xAE);   // Testbyte senden ...
    if (inb(port + 0) != 0xAE) {   // ... und es muss zurückkommen
        return false;       // kein UART an dieser Adresse
    }
    outb(port + 4, 0x0F);   // Normalbetrieb
    return true;
}

static void uart_putc(uint16_t port, char c) {
    while ((inb(port + 5) & 0x20) == 0) {
        // warten, bis der Sendepuffer frei ist
    }
    outb(port, (uint8_t)c);
}

bool serial_init(void) {
    com1_ok = uart_init(COM1);
    return com1_ok;
}

void serial_putc(char c) {
    if (!com1_ok) {
        return;
    }
    if (c == '\n') {
        uart_putc(COM1, '\r');  // Terminals erwarten CR+LF
    }
    uart_putc(COM1, c);
}

void serial_puts(const char *s) {
    while (*s) {
        serial_putc(*s++);
    }
}

int serial_poll(void) {
    if (!com1_ok || (inb(COM1 + 5) & 0x01) == 0) {
        return -1;
    }
    return inb(COM1);
}

bool serial2_init(void) {
    com2_ok = uart_init(COM2);
    return com2_ok;
}

void serial2_write(const char *s, size_t n) {
    if (!com2_ok) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        uart_putc(COM2, s[i]);     // roh, ohne CR: das ist eine Datei, kein Terminal
    }
}
