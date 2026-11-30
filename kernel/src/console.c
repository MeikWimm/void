#include <stddef.h>
#include <stdint.h>
#include "console.h"
#include "font.h"
#include "heap.h"

/*
 * Der Framebuffer ist ein einfaches Stück Speicher: Pixel (x, y) liegt bei
 * address + y * pitch + x * 4. Alles, was wir dort hineinschreiben, erscheint
 * sofort auf dem Bildschirm. Eine "Textkonsole" ist also nur Buchhaltung:
 * welches Zeichen steht in welcher Zelle, und wie malt man es.
 */

#define MAX_PARAMS 4

static struct {
    volatile uint32_t *fb;
    size_t   stride;            // Pixel pro Bildschirmzeile (pitch / 4)
    size_t   width, height;     // in Pixeln
    size_t   cols, rows;        // in Zeichen
    size_t   col, row;          // Cursorposition
    uint8_t  rshift, gshift, bshift;

    uint8_t  fg_idx, bg_idx;    // aktuelle Farben als Palettenindex (0..15), bg 0xFF = Standard
    bool     bright;

    // UTF-8-Decoder
    uint32_t cp;                // bisher dekodierter Codepoint
    int      utf8_left;         // wie viele Folgebytes noch fehlen
    uint32_t utf8_min;          // kleinster gültiger Wert für diese Länge (sonst "überlang")

    // ANSI-Escape-Parser
    enum { ST_NORMAL, ST_ESC, ST_CSI } state;
    int      params[MAX_PARAMS];
    int      nparams;

    bool     ready;

    /*
     * Schattenbild (ab console_use_shadow, also sobald es einen Heap gibt): gezeichnet
     * wird in eine Kopie im RAM, auf den echten Framebuffer kommen nur geänderte Stellen
     * (console_flush). Grund: Framebuffer-Speicher ist "write-combining" — schreiben geht
     * schnell, LESEN ist sehr langsam. Scrollen musste bisher den ganzen Bildschirm lesen.
     * Die Zeilen im Schattenbild sind ein Ring: Scrollen ist nur "top + 1", nichts wird kopiert.
     */
    uint32_t *shadow;           // NULL = direkt in den Framebuffer zeichnen
    size_t   sstride;           // Pixel pro Zeile im Schattenbild (= cols * FONT_WIDTH)
    size_t   top;               // welche Schattenzeile gerade oben auf dem Bildschirm steht
    bool     all_dirty;         // nach Scrollen/Löschen: alles neu übertragen
    struct { uint16_t lo, hi; } dirty[CONSOLE_MAX_ROWS];   // geänderte Spalten [lo, hi) je Textzeile
    struct console_stats stats;
    bool     cont[CONSOLE_MAX_ROWS];    // Zeile r ist die Fortsetzung von r - 1 (automatisch umgebrochen)
    bool     suspended;         // Etappe 20: der Bildschirm gehört gerade einem Programm
} con;

/* Die 16 Standard-ANSI-Farben (0–7 normal, 8–15 hell), als 0xRRGGBB. */
static const uint32_t palette[16] = {
    0x1a1625, 0xe06c75, 0x98c379, 0xe5c07b, 0x61afef, 0xc678dd, 0x56b6c2, 0xc8c8d0,
    0x5c5770, 0xff7b86, 0xb5e890, 0xffd88a, 0x82c4ff, 0xe09cf5, 0x7fd9e3, 0xffffff,
};
#define DEFAULT_FG 7
#define DEFAULT_BG_RGB 0x120e1c     // dunkles Violett — passend zu "void"
#define BG_DEFAULT 0xFF

/* 0xRRGGBB in das Pixelformat des Framebuffers umrechnen. */
static uint32_t pixel(uint32_t rgb) {
    uint32_t r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
    return (r << con.rshift) | (g << con.gshift) | (b << con.bshift);
}

static uint32_t fg_pixel(void) {
    uint8_t idx = con.fg_idx;
    if (con.bright && idx < 8) {
        idx += 8;
    }
    return pixel(palette[idx]);
}

static uint32_t bg_pixel(void) {
    return pixel(con.bg_idx == BG_DEFAULT ? DEFAULT_BG_RGB : palette[con.bg_idx]);
}

static void fill_rect(size_t x0, size_t y0, size_t w, size_t h, uint32_t px) {
    for (size_t y = y0; y < y0 + h; y++) {
        volatile uint32_t *line = con.fb + y * con.stride;
        for (size_t x = x0; x < x0 + w; x++) {
            line[x] = px;
        }
    }
}

/* Pixelzeile y (0..15) der Textzeile row: im Schattenbild, falls es eins gibt, sonst im Framebuffer. */
static volatile uint32_t *row_line(size_t row, size_t y) {
    if (con.shadow != NULL) {
        size_t r = (con.top + row) % con.rows;
        return con.shadow + (r * FONT_HEIGHT + y) * con.sstride;
    }
    return con.fb + (row * FONT_HEIGHT + y) * con.stride;
}

static void mark_dirty(size_t row, size_t lo, size_t hi) {
    if (con.shadow == NULL || row >= CONSOLE_MAX_ROWS) {
        return;
    }
    if (con.dirty[row].hi <= con.dirty[row].lo) {
        con.dirty[row].lo = (uint16_t)lo;
        con.dirty[row].hi = (uint16_t)hi;
        return;
    }
    if (lo < con.dirty[row].lo) con.dirty[row].lo = (uint16_t)lo;
    if (hi > con.dirty[row].hi) con.dirty[row].hi = (uint16_t)hi;
}

/* Eine ganze Textzeile mit der Standard-Hintergrundfarbe füllen. */
static void clear_row(size_t row) {
    uint32_t px = pixel(DEFAULT_BG_RGB);
    for (size_t y = 0; y < FONT_HEIGHT; y++) {
        volatile uint32_t *line = row_line(row, y);
        for (size_t x = 0; x < con.cols * FONT_WIDTH; x++) {
            line[x] = px;
        }
    }
    mark_dirty(row, 0, con.cols);
}

/* Typografische Zeichen außerhalb des Fonts durch ASCII-Verwandte ersetzen. */
uint32_t console_fallback(uint32_t cp) {
    switch (cp) {
    case 0x2010: case 0x2011: case 0x2012:
    case 0x2013: case 0x2014: case 0x2212: return '-';   // Bindestriche, Gedankenstriche, Minus
    case 0x2018: case 0x2019: case 0x201A: return '\'';
    case 0x201C: case 0x201D: case 0x201E: return '"';
    case 0x2022: case 0x2219:              return 0xB7;  // Aufzählungspunkt -> Mittelpunkt
    case 0x2192:                           return '>';   // Pfeil nach rechts
    case 0x2500: case 0x2501:              return '-';   // Rahmenlinie
    case 0x20AC:                           return 'E';   // Euro-Zeichen
    default:                               return '?';
    }
}

static void draw_glyph(uint32_t cp, size_t col, size_t row) {
    if (cp < FONT_FIRST || cp > FONT_LAST) {
        cp = console_fallback(cp);
    }
    const uint8_t *glyph = font_glyphs[cp - FONT_FIRST];
    uint32_t fg = fg_pixel(), bg = bg_pixel();
    size_t x0 = col * FONT_WIDTH;

    for (size_t y = 0; y < FONT_HEIGHT; y++) {
        volatile uint32_t *line = row_line(row, y) + x0;
        uint8_t bits = glyph[y];
        for (size_t x = 0; x < FONT_WIDTH; x++) {
            line[x] = (bits & (0x80 >> x)) ? fg : bg;
        }
    }
    mark_dirty(row, col, col + 1);
    con.stats.glyphs++;
}

/* Alles eine Textzeile nach oben schieben, unterste Zeile leeren. */
static void scroll(void) {
    con.stats.scrolls++;
    if (con.shadow != NULL) {
        // Ring: die bisher oberste Zeile wird zur untersten — nichts kopieren, nur leeren
        con.top = (con.top + 1) % con.rows;
        clear_row(con.rows - 1);
        con.all_dirty = true;
        return;
    }
    // Ohne Schattenbild (früh im Start): den Framebuffer lesen und verschieben — langsam
    size_t line_px = FONT_HEIGHT * con.stride;
    size_t total = (con.rows - 1) * line_px;
    // Bewusst eine einfache Schleife statt memmove: der Framebuffer ist
    // volatile, und wir wollen nicht, dass der Compiler daraus etwas Schlaues macht.
    for (size_t i = 0; i < total; i++) {
        con.fb[i] = con.fb[i + line_px];
    }
    fill_rect(0, (con.rows - 1) * FONT_HEIGHT, con.cols * FONT_WIDTH, FONT_HEIGHT,
              pixel(DEFAULT_BG_RGB));
}

static void newline(bool wrapped) {
    con.col = 0;
    if (++con.row >= con.rows) {
        scroll();
        con.row = con.rows - 1;
        // die Merker wandern mit den Zeilen nach oben
        size_t n = con.rows < CONSOLE_MAX_ROWS ? con.rows : CONSOLE_MAX_ROWS;
        for (size_t r = 0; r + 1 < n; r++) {
            con.cont[r] = con.cont[r + 1];
        }
    }
    if (con.row < CONSOLE_MAX_ROWS) {
        con.cont[con.row] = wrapped;
    }
}

static void put_codepoint(uint32_t cp) {
    switch (cp) {
    case '\n':
        newline(false);
        return;
    case '\r':
        con.col = 0;
        return;
    case '\t':
        do {
            put_codepoint(' ');
        } while (con.col % 8 != 0);
        return;
    case '\b':
        if (con.col > 0) {
            con.col--;
        } else if (con.row > 0 && con.row < CONSOLE_MAX_ROWS && con.cont[con.row]) {
            // nur über einen AUTOMATISCHEN Umbruch zurück (lange Eingabezeile) — nie in eine Zeile,
            // die mit \n endete: sonst könnte ein Programm ältere Kernel-Meldungen überschreiben
            con.row--;
            con.col = con.cols - 1;
        }
        return;
    }
    if (con.col >= con.cols) {
        newline(true);
    }
    draw_glyph(cp, con.col, con.row);
    con.col++;
}

void console_reset_parser(void) {
    con.state = ST_NORMAL;
    con.utf8_left = 0;
    con.fg_idx = DEFAULT_FG;
    con.bg_idx = BG_DEFAULT;
    con.bright = false;
}

void console_disable(void) {
    con.ready = false;
}

void console_clear(void) {
    if (con.shadow != NULL) {
        con.top = 0;
        for (size_t r = 0; r < con.rows; r++) {
            clear_row(r);
        }
        con.all_dirty = true;
    } else {
        fill_rect(0, 0, con.width, con.height, pixel(DEFAULT_BG_RGB));
    }
    con.col = con.row = 0;
    for (size_t r = 0; r < CONSOLE_MAX_ROWS; r++) {
        con.cont[r] = false;
    }
}

/* Geänderte Stellen des Schattenbilds in den Framebuffer übertragen (nur schreiben, nie lesen). */
void console_flush(void) {
    if (!con.ready || con.shadow == NULL || con.suspended) {
        return;                 // angehalten: die Änderungen bleiben vorgemerkt
    }
    bool any = false;
    for (size_t r = 0; r < con.rows && r < CONSOLE_MAX_ROWS; r++) {
        size_t lo = con.dirty[r].lo, hi = con.dirty[r].hi;
        if (con.all_dirty) {
            lo = 0;
            hi = con.cols;
        }
        if (hi <= lo) {
            continue;
        }
        any = true;
        size_t x0 = lo * FONT_WIDTH, n = (hi - lo) * FONT_WIDTH;
        for (size_t y = 0; y < FONT_HEIGHT; y++) {
            const uint32_t *src = (const uint32_t *)row_line(r, y) + x0;
            volatile uint32_t *dst = con.fb + (r * FONT_HEIGHT + y) * con.stride + x0;
            for (size_t x = 0; x < n; x++) {
                dst[x] = src[x];
            }
        }
        con.stats.pixels_copied += (uint64_t)n * FONT_HEIGHT;
        con.dirty[r].lo = con.dirty[r].hi = 0;
    }
    con.all_dirty = false;
    con.stats.flushes += any;
}

bool console_use_shadow(void) {
    if (!con.ready || con.shadow != NULL || con.rows > CONSOLE_MAX_ROWS) {
        return false;
    }
    size_t sstride = con.cols * FONT_WIDTH;
    size_t bytes = sstride * con.rows * FONT_HEIGHT * sizeof(uint32_t);
    uint32_t *buf = kmalloc(bytes);
    if (buf == NULL) {
        return false;
    }
    // Ein einziges Mal den Framebuffer lesen: was schon auf dem Bildschirm steht, übernehmen
    for (size_t y = 0; y < con.rows * FONT_HEIGHT; y++) {
        for (size_t x = 0; x < sstride; x++) {
            buf[y * sstride + x] = con.fb[y * con.stride + x];
        }
    }
    con.sstride = sstride;
    con.top = 0;
    con.shadow = buf;
    con.stats.shadow_bytes = bytes;
    return true;
}

uint32_t console_palette(int idx) {
    return idx < 0 || idx >= 16 ? DEFAULT_BG_RGB : palette[idx];
}

uint32_t console_default_bg(void) {
    return DEFAULT_BG_RGB;
}

bool console_suspend(bool on) {
    if (on && con.shadow == NULL) {
        return false;           // ohne Schattenbild ginge der Text verloren
    }
    if (con.suspended && !on) {
        con.all_dirty = true;   // alles, was inzwischen kam, und was der Desktop übermalt hat
        con.suspended = false;
        console_flush();
        // Ränder rechts und unten, die kein ganzes Zeichen fassen: die Konsole zeichnet dort nie (Review-Fund)
        uint32_t px = pixel(DEFAULT_BG_RGB);
        if (con.width > con.cols * FONT_WIDTH) {
            fill_rect(con.cols * FONT_WIDTH, 0, con.width - con.cols * FONT_WIDTH, con.height, px);
        }
        if (con.height > con.rows * FONT_HEIGHT) {
            fill_rect(0, con.rows * FONT_HEIGHT, con.width, con.height - con.rows * FONT_HEIGHT, px);
        }
    }
    con.suspended = on;
    return true;
}

bool console_suspended(void) {
    return con.suspended;
}

bool console_framebuffer(volatile uint32_t **fb, size_t *stride, size_t *w, size_t *h, uint8_t *rs, uint8_t *gs,
                         uint8_t *bs) {
    if (!con.ready) {
        return false;
    }
    *fb = con.fb;
    *stride = con.stride;
    *w = con.width;
    *h = con.height;
    *rs = con.rshift;
    *gs = con.gshift;
    *bs = con.bshift;
    return true;
}

const struct console_stats *console_stats(void) {
    return &con.stats;
}

/* Eine fertige ESC[...]-Sequenz ausführen. */
static void csi_dispatch(char cmd) {
    if (con.nparams == 0) {
        con.params[con.nparams++] = 0;  // fehlender Parameter zählt als 0
    }
    switch (cmd) {
    case 'm':
        for (int i = 0; i < con.nparams; i++) {
            int p = con.params[i];
            if (p == 0)                   { con.fg_idx = DEFAULT_FG; con.bg_idx = BG_DEFAULT; con.bright = false; }
            else if (p == 1)              { con.bright = true; }
            else if (p == 22)             { con.bright = false; }
            else if (p >= 30 && p <= 37)  { con.fg_idx = p - 30; }
            else if (p == 39)             { con.fg_idx = DEFAULT_FG; }
            else if (p >= 40 && p <= 47)  { con.bg_idx = p - 40; }
            else if (p == 49)             { con.bg_idx = BG_DEFAULT; }
            else if (p >= 90 && p <= 97)  { con.fg_idx = p - 90 + 8; }
            else if (p >= 100 && p <= 107){ con.bg_idx = p - 100 + 8; }
        }
        break;
    case 'J':
        if (con.params[0] == 2) {
            console_clear();
        }
        break;
    case 'H':
        con.col = con.row = 0;
        break;
    }
}

/* Ein Byte verarbeiten: erst Escape-Sequenzen, dann UTF-8, dann zeichnen. */
void console_putc(char ch) {
    if (!con.ready) {
        return;
    }
    uint8_t c = (uint8_t)ch;

    switch (con.state) {
    case ST_ESC:
        if (c == '[') {
            con.state = ST_CSI;
            con.nparams = 0;
            con.params[0] = 0;
        } else {
            con.state = ST_NORMAL;
        }
        return;
    case ST_CSI:
        if (c >= '0' && c <= '9') {
            if (con.nparams == 0) {
                con.nparams = 1;
            }
            int *p = &con.params[con.nparams - 1];
            if (*p < 10000) {               // begrenzen: ESC[99999999999m darf nicht überlaufen
                *p = *p * 10 + (c - '0');
            }
        } else if (c == ';') {
            if (con.nparams == 0) {
                con.nparams = 1;            // ";5m" => erster Parameter 0
            }
            if (con.nparams < MAX_PARAMS) {
                con.params[con.nparams++] = 0;
            }
        } else {
            csi_dispatch((char)c);
            con.state = ST_NORMAL;
        }
        return;
    case ST_NORMAL:
        break;
    }

    if (c == 0x1b) {
        con.state = ST_ESC;
        con.utf8_left = 0;
        return;
    }

    // UTF-8: 0xxxxxxx = 1 Byte, 110xxxxx = 2, 1110xxxx = 3, 11110xxx = 4, 10xxxxxx = Folgebyte
    if (c < 0x80) {
        con.utf8_left = 0;
        put_codepoint(c);
    } else if ((c & 0xC0) == 0x80) {
        if (con.utf8_left == 0) {
            put_codepoint('?');             // Folgebyte ohne Startbyte
            return;
        }
        con.cp = (con.cp << 6) | (c & 0x3F);
        if (--con.utf8_left == 0) {
            // Überlang kodiert (z. B. \n in 3 Bytes), Surrogat oder zu groß: nie als Steuerzeichen wirken lassen
            bool bad = con.cp < con.utf8_min || (con.cp >= 0xD800 && con.cp < 0xE000) || con.cp > 0x10FFFF;
            put_codepoint(bad ? '?' : con.cp);
        }
    } else if ((c & 0xE0) == 0xC0) {
        con.cp = c & 0x1F;
        con.utf8_left = 1;
        con.utf8_min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        con.cp = c & 0x0F;
        con.utf8_left = 2;
        con.utf8_min = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
        con.cp = c & 0x07;
        con.utf8_left = 3;
        con.utf8_min = 0x10000;
    } else {
        put_codepoint('?');
    }
}

bool console_init(struct limine_framebuffer *fb) {
    if (fb == NULL || fb->bpp != 32 || fb->memory_model != LIMINE_FRAMEBUFFER_RGB) {
        return false;
    }
    con.fb      = fb->address;
    con.stride  = fb->pitch / 4;
    con.width   = fb->width;
    con.height  = fb->height;
    con.cols    = fb->width / FONT_WIDTH;
    con.rows    = fb->height / FONT_HEIGHT;
    con.rshift  = fb->red_mask_shift;
    con.gshift  = fb->green_mask_shift;
    con.bshift  = fb->blue_mask_shift;
    con.fg_idx  = DEFAULT_FG;
    con.bg_idx  = BG_DEFAULT;
    con.ready   = true;
    console_clear();
    return true;
}

size_t console_cols(void) {
    return con.ready ? con.cols : 0;
}
