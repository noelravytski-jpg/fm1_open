/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Host test for app/text_uk.h: the 21 own Ukrainian glyphs are lit, fit the
 * 7-row font and are all different. Built and run by tests/screen-uk.test.js. */
#include <stdio.h>
#include <string.h>
#include "text_uk.h"

int main(void)
{
    int failures = 0;
    for (unsigned i = 0; i < UK_GLYPH_COUNT; ++i) {
        unsigned lit = 0;
        for (unsigned c = 0; c < 5; ++c) {
            lit |= uk_glyphs[i][c];
            if (uk_glyphs[i][c] & 0x80) { printf("glyph %u uses row 8\n", i); ++failures; }
        }
        if (!lit) { printf("glyph %u is blank\n", i); ++failures; }
        for (unsigned j = 0; j < i; ++j)
            if (!memcmp(uk_glyphs[i], uk_glyphs[j], 5)) { printf("glyphs %u and %u are equal\n", j, i); ++failures; }
    }
    if (UK_GLYPH_FIRST + UK_GLYPH_COUNT > 0x100) { printf("glyph bytes overflow\n"); ++failures; }
    if (failures) return 1;
    printf("ok %u glyphs\n", (unsigned)UK_GLYPH_COUNT);
    return 0;
}
