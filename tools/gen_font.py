#!/usr/bin/env python3
"""Generates src/font8x16.h from GNU Unifont (GPLv2+ with the font embedding exception).

    curl -sLO https://unifoundry.com/pub/unifont/unifont-16.0.04/font-builds/unifont-16.0.04.hex.gz
    gunzip unifont-16.0.04.hex.gz
    python3 tools/gen_font.py unifont-16.0.04.hex > src/font8x16.h
"""
import sys

RANGES = [(0x20, 0x7E), (0xA0, 0xFF), (0x400, 0x45F), (0x2013, 0x2014), (0x2022, 0x2022),
          (0x2026, 0x2026), (0x2116, 0x2116)]

glyphs = {}
with open(sys.argv[1]) as f:
    for line in f:
        cp, data = line.strip().split(':')
        cp = int(cp, 16)
        if len(data) == 32 and any(a <= cp <= b for a, b in RANGES):
            glyphs[cp] = [int(data[i:i + 2], 16) for i in range(0, 32, 2)]

cps = sorted(glyphs)
print('/* 8x16 glyphs from GNU Unifont 16.0.04 (GPLv2+ with the font embedding exception).')
print(' * Bit 7 is the leftmost pixel. Regenerate with tools/gen_font.py. */')
print('#ifndef XREAL_FONT8X16_H\n#define XREAL_FONT8X16_H\n')
print('#define FONT8X16_COUNT %d' % len(cps))
print('static const unsigned short font8x16_cp[FONT8X16_COUNT] = {')
for i in range(0, len(cps), 12):
    print('    ' + ', '.join('0x%04x' % c for c in cps[i:i + 12]) + ',')
print('};')
print('static const unsigned char font8x16[FONT8X16_COUNT][16] = {')
for c in cps:
    print('    {' + ', '.join('0x%02x' % b for b in glyphs[c]) + '},')
print('};\n\n#endif')
