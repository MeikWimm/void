#pragma once
#include <stdbool.h>
#include <stddef.h>

/* COM1 — die Konsole. QEMU leitet sie mit -serial stdio ins Terminal. */
bool serial_init(void);
void serial_putc(char c);
void serial_puts(const char *s);
int  serial_poll(void);      // empfangenes Zeichen oder -1 (wartet nicht)

/* COM2 — nur für den Trace-Export (tools/trace.py). false = kein zweiter UART vorhanden. */
bool serial2_init(void);
void serial2_write(const char *s, size_t n);
