#pragma once
#include <stdint.h>

/*
 * Eingebaute Bitmap-Schrift: 8x16 Pixel pro Zeichen, ein Byte pro Pixelzeile,
 * Bit 7 = linkes Pixel. Enthält Unicode U+0020..U+00FF (ASCII + Latin-1),
 * indiziert mit (codepoint - FONT_FIRST). Erzeugt von tools/psf2c.py.
 */

#define FONT_WIDTH  8
#define FONT_HEIGHT 16
#define FONT_FIRST  0x20
#define FONT_LAST   0xFF

extern const uint8_t font_glyphs[FONT_LAST - FONT_FIRST + 1][FONT_HEIGHT];
