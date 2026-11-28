#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <limine.h>

/*
 * Text-Konsole auf dem Framebuffer.
 *
 * Versteht UTF-8 (Zeichen bis U+00FF, also auch ä ö ü ß) und einen kleinen
 * Teil der ANSI-Escape-Sequenzen:
 *   ESC[<n>m   Farben/Attribute: 0 Reset, 1 hell, 30–37/90–97 Vordergrund,
 *              40–47/100–107 Hintergrund, 39/49 Standardfarbe
 *   ESC[2J     Bildschirm löschen
 *   ESC[H      Cursor nach oben links
 * Weil die serielle Konsole dieselben Bytes bekommt, sehen Farben im
 * Terminal und auf dem Bildschirm gleich aus.
 */

bool console_init(struct limine_framebuffer *fb);
void console_putc(char c);
void console_clear(void);
size_t console_cols(void);   // Zeichen pro Zeile, 0 = kein Bildschirm

/* Für panic: Escape/UTF-8-Zustand verwerfen bzw. Bildschirmausgabe ganz abschalten. */
void console_reset_parser(void);
void console_disable(void);
void console_reset_decoder(void);   // halbe Escape-/UTF-8-Sequenz verwerfen (Farben bleiben)

/* ANSI-Farbcodes zum Einbauen in Strings, z. B. kprintf(ANSI_RED "Fehler" ANSI_RESET) */
#define ANSI_RESET   "\x1b[0m"
#define ANSI_BOLD    "\x1b[1m"
#define ANSI_RED     "\x1b[31m"
#define ANSI_GREEN   "\x1b[32m"
#define ANSI_YELLOW  "\x1b[33m"
#define ANSI_BLUE    "\x1b[34m"
#define ANSI_MAGENTA "\x1b[35m"
#define ANSI_CYAN    "\x1b[36m"
#define ANSI_GRAY    "\x1b[90m"
