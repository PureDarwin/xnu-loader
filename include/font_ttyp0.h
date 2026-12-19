/* font_ttyp0.h - UW ttyp0 8x16 glyphs, generated into font_ttyp0.c */
#ifndef FONT_TTYP0_H
#define FONT_TTYP0_H

#include <efi.h>

// U+0020..U+007E, then U+00A0..U+00FF. 16 rows each, MSB = leftmost pixel.
#define FONT_TTYP0_GLYPHS 191

extern CONST UINT8 font_ttyp0_8x16[FONT_TTYP0_GLYPHS][16];

#endif
