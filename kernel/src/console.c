#include <stddef.h>
#include <stdint.h>
#include "console.h"
#include "font.h"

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

    // ANSI-Escape-Parser
    enum { ST_NORMAL, ST_ESC, ST_CSI } state;
    int      params[MAX_PARAMS];
    int      nparams;

    bool     ready;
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

/* Typografische Zeichen außerhalb des Fonts durch ASCII-Verwandte ersetzen. */
static uint32_t fallback(uint32_t cp) {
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
        cp = fallback(cp);
    }
    const uint8_t *glyph = font_glyphs[cp - FONT_FIRST];
    uint32_t fg = fg_pixel(), bg = bg_pixel();
    size_t x0 = col * FONT_WIDTH, y0 = row * FONT_HEIGHT;

    for (size_t y = 0; y < FONT_HEIGHT; y++) {
        volatile uint32_t *line = con.fb + (y0 + y) * con.stride + x0;
        uint8_t bits = glyph[y];
        for (size_t x = 0; x < FONT_WIDTH; x++) {
            line[x] = (bits & (0x80 >> x)) ? fg : bg;
        }
    }
}

/* Alles eine Textzeile nach oben schieben, unterste Zeile leeren. */
static void scroll(void) {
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

static void newline(void) {
    con.col = 0;
    if (++con.row >= con.rows) {
        scroll();
        con.row = con.rows - 1;
    }
}

static void put_codepoint(uint32_t cp) {
    switch (cp) {
    case '\n':
        newline();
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
        } else if (con.row > 0) {
            con.row--;                  // über einen Zeilenumbruch zurück ans Ende der vorigen Zeile
            con.col = con.cols - 1;
        }
        return;
    }
    if (con.col >= con.cols) {
        newline();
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

void console_reset_decoder(void) {
    con.state = ST_NORMAL;
    con.utf8_left = 0;
}

void console_disable(void) {
    con.ready = false;
}

void console_clear(void) {
    fill_rect(0, 0, con.width, con.height, pixel(DEFAULT_BG_RGB));
    con.col = con.row = 0;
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
            put_codepoint(con.cp);
        }
    } else if ((c & 0xE0) == 0xC0) {
        con.cp = c & 0x1F;
        con.utf8_left = 1;
    } else if ((c & 0xF0) == 0xE0) {
        con.cp = c & 0x0F;
        con.utf8_left = 2;
    } else if ((c & 0xF8) == 0xF0) {
        con.cp = c & 0x07;
        con.utf8_left = 3;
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
