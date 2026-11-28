#pragma once
#include <stdbool.h>

/* COM1 — die serielle Schnittstelle. QEMU leitet sie mit -serial stdio ins Terminal. */

bool serial_init(void);
void serial_putc(char c);
void serial_puts(const char *s);
int  serial_poll(void);      // empfangenes Zeichen oder -1 (wartet nicht)
