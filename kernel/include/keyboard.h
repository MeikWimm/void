#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * PS/2-Tastatur mit deutschem Layout (QWERTZ).
 *
 * Bei jedem Tastendruck (und beim Loslassen!) schickt die Tastatur einen
 * "Scancode" — eine Tastennummer, keinen Buchstaben. Der Controller (8042)
 * meldet ihn über IRQ 1, unser Handler liest ihn von Port 0x60 und übersetzt
 * ihn mit Hilfe von Shift/AltGr/Caps-Lock-Zustand in ein Unicode-Zeichen.
 */

/* Sondertasten (außerhalb des Unicode-Bereichs, den wir benutzen) */
#define KEY_UP     0x110001
#define KEY_DOWN   0x110002
#define KEY_LEFT   0x110003
#define KEY_RIGHT  0x110004
#define KEY_ESC    0x1B

void     keyboard_init(void);
bool     keyboard_ready(void);
int32_t  keyboard_getc(void);           // nächstes Zeichen (Unicode) oder -1
int32_t  keyboard_get_scancode(void);   // nächster roher Scancode (für den Schritt-Modus) oder -1
uint8_t  keyboard_config(void);         // Konfigurationsbyte des Controllers (nach Init)
uint64_t keyboard_irqs(void);           // Anzahl IRQ-1-Interrupts
