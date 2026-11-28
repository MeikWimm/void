#!/usr/bin/env python3
"""Wandelt einen PSF2-Konsolenfont (8 Pixel breit) in ein C-Array um.

Exportiert werden die Glyphen für Unicode U+0020..U+007E (ASCII) und
U+00A0..U+00FF (Latin-1, also z. B. ä ö ü ß). Der Kernel indiziert die
Tabelle direkt mit dem Codepoint (siehe font.h).

Aufruf:  tools/psf2c.py /usr/lib/kbd/consolefonts/Lat2-Terminus16.psfu.gz > kernel/src/font.c
"""
import gzip
import struct
import sys

path = sys.argv[1]
data = (gzip.open if path.endswith(".gz") else open)(path, "rb").read()

magic, version, hdrsize, flags, count, charsize, height, width = struct.unpack_from("<8I", data, 0)
if magic != 0x864AB572:
    sys.exit("kein PSF2-Font")
if width != 8:
    sys.exit("nur 8 Pixel breite Fonts werden unterstützt")

glyphs = [data[hdrsize + i * charsize: hdrsize + (i + 1) * charsize] for i in range(count)]

# Unicode-Tabelle: pro Glyph UTF-8-Zeichen, abgeschlossen mit 0xFF; 0xFE leitet Sequenzen ein (ignoriert)
cp_to_glyph = {}
if flags & 1:
    table = data[hdrsize + count * charsize:]
    for idx, entry in enumerate(table.split(b"\xff")[:count]):
        singles = entry.split(b"\xfe")[0]
        for ch in singles.decode("utf-8", errors="ignore"):
            cp_to_glyph.setdefault(ord(ch), idx)
else:
    cp_to_glyph = {i: i for i in range(count)}

FIRST, LAST = 0x20, 0xFF
blank = bytes(height)

print("/*")
print(" * Automatisch erzeugt von tools/psf2c.py — nicht von Hand bearbeiten.")
print(" *")
print(" * Schrift: Terminus Font, 8x16 (aus Lat2-Terminus16.psfu.gz)")
print(" * Copyright (C) 2020 Dimitar Toshkov Zhekov")
print(" * Lizenz: SIL Open Font License, Version 1.1 — https://openfontlicense.org")
print(" */")
print()
print('#include "font.h"')
print()
print(f"const uint8_t font_glyphs[FONT_LAST - FONT_FIRST + 1][FONT_HEIGHT] = {{")
for cp in range(FIRST, LAST + 1):
    if 0x7F <= cp < 0xA1:
        g = blank                              # DEL, C1-Steuerzeichen, geschütztes Leerzeichen
    elif cp in cp_to_glyph:
        g = glyphs[cp_to_glyph[cp]]
    else:
        g = glyphs[cp_to_glyph[ord("?")]]      # Zeichen fehlt im Font
    label = chr(cp) if cp != 0x5C else "backslash"
    if 0x7F <= cp < 0xA1 or cp == 0xAD:
        label = f"U+{cp:04X}"
    row = ", ".join(f"0x{b:02x}" for b in g[:height])
    print(f"    /* {label:>9} */ {{ {row} }},")
print("};")
