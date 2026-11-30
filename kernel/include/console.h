#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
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

/*
 * Schattenbild: ab console_use_shadow() (braucht den Heap) wird in eine Kopie im RAM
 * gezeichnet; console_flush() überträgt die geänderten Stellen auf den Bildschirm.
 * Wer console_putc aufruft, muss danach irgendwann console_flush aufrufen (kprintf.c tut das).
 */
#define CONSOLE_MAX_ROWS 256
bool console_use_shadow(void);
void console_flush(void);

struct console_stats {
    uint64_t shadow_bytes;      // 0 = kein Schattenbild
    uint64_t glyphs, scrolls, flushes, pixels_copied;
};
const struct console_stats *console_stats(void);
void console_clear(void);
size_t console_cols(void);   // Zeichen pro Zeile, 0 = kein Bildschirm

/*
 * Etappe 20: Gehört der Bildschirm einem Programm (dem Fenster-Dienst), zeichnet die Konsole weiter
 * ins Schattenbild, überträgt aber nichts mehr. console_suspend(false) zeigt danach den ganzen Text
 * wieder (eine Panic tut das immer). Ohne Schattenbild lässt sich nicht anhalten (false).
 */
bool console_suspend(bool on);
uint32_t console_palette(int idx);      // Etappe 20b: die 16 ANSI-Farben (0xRRGGBB) — auch für Terminals
uint32_t console_default_bg(void);
uint32_t console_fallback(uint32_t cp);  // Zeichen außerhalb der Schrift: ASCII-Verwandter (— wird -) oder ?
bool console_suspended(void);
/* Für gfx.c: der Framebuffer — Adresse, Pixel pro Zeile, Größe, Lage der Farbanteile */
bool console_framebuffer(volatile uint32_t **fb, size_t *stride, size_t *w, size_t *h, uint8_t *rs, uint8_t *gs,
                         uint8_t *bs);

/* Für panic: Escape/UTF-8-Zustand verwerfen bzw. Bildschirmausgabe ganz abschalten. */
void console_reset_parser(void);
void console_disable(void);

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
