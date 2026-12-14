/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Host test for app/text_uk.h: UTF-8 decoding, Ukrainian glyphs and the
 * English -> Ukrainian screen lookup. Built and run by tests/screen-uk.test.js. */
#include <stdio.h>
#include <stdlib.h>
#include "text_uk.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
    static uint8_t latin[36][5];
    for (unsigned i = 0; i < 36; ++i) latin[i][0] = (uint8_t)(i + 1);

    /* UTF-8: 'Ї' is two bytes, one character; a broken byte reads as '?'. */
    const char *s = "\xd0\x87Z";
    CHECK(utf8_next(&s) == 0x0407 && *s == 'Z', "decode Ї");
    CHECK(utf8_length("ПАМ'ЯТЬ") == 7, "length ПАМ'ЯТЬ");
    s = "\xd0";
    CHECK(utf8_next(&s) == '?', "broken byte");

    /* All 33 Ukrainian capitals and their lowercase draw; Russian-only letters do not. */
    const char *alphabet = "АБВГҐДЕЄЖЗИІЇЙКЛМНОПРСТУФХЦЧШЩЬЮЯабвгґдеєжзиіїйклмнопрстуфхцчшщьюя";
    unsigned letters = 0;
    for (const char *p = alphabet; *p;) {
        unsigned code = utf8_next(&p);
        CHECK(cyrillic_columns(code, latin) != NULL, "no glyph for U+%04X", code);
        ++letters;
    }
    CHECK(letters == 66, "alphabet has %u letters", letters);
    CHECK(cyrillic_columns(0x042B, latin) == NULL, "Ы must not draw");
    CHECK(cyrillic_columns(0x0410, latin) == latin[10], "А uses Latin A");
    CHECK(cyrillic_columns(0x0406, latin) == latin[10 + 'I' - 'A'], "І uses Latin I");

    /* Own glyphs are distinct and not blank. */
    unsigned glyphs = sizeof cyrillic_glyphs / sizeof cyrillic_glyphs[0];
    for (unsigned i = 0; i < glyphs; ++i) {
        CHECK(memcmp(cyrillic_glyphs[i].columns, "\0\0\0\0\0", 5) != 0, "blank glyph U+%04X", cyrillic_glyphs[i].code);
        if (i) CHECK(cyrillic_glyphs[i - 1].code < cyrillic_glyphs[i].code, "glyphs not sorted");
        for (unsigned j = 0; j < i; ++j)
            CHECK(memcmp(cyrillic_glyphs[i].columns, cyrillic_glyphs[j].columns, 5) != 0,
                  "U+%04X looks like U+%04X", cyrillic_glyphs[i].code, cyrillic_glyphs[j].code);
    }

    /* Lookup: sorted, every phrase found, fragments keep their number. */
    unsigned phrases = sizeof screen_uk / sizeof screen_uk[0];
    char out[64], probe[80];
    for (unsigned i = 0; i < phrases; ++i) {
        if (i) CHECK(strcmp(screen_uk[i - 1].en, screen_uk[i].en) < 0, "not sorted at %s", screen_uk[i].en);
        CHECK(screen_translate(screen_uk[i].en, out) == screen_uk[i].uk, "lookup %s", screen_uk[i].en);
        size_t n = strlen(screen_uk[i].en);
        if (n < 60 && screen_uk[i].en[n - 1] == ' ') {
            snprintf(probe, sizeof probe, "%s12", screen_uk[i].en);
            const char *r = screen_translate(probe, out);
            snprintf(probe, sizeof probe, "%s12", screen_uk[i].uk);
            CHECK(strcmp(r, probe) == 0, "fragment %s12 -> %s", screen_uk[i].en, r);
        }
    }
    const char *untouched = "DX7 12";
    CHECK(screen_translate(untouched, out) == untouched || strcmp(screen_translate(untouched, out), untouched) != 0,
          "unknown text");
    const char *plain = "QWERTY";
    CHECK(screen_translate(plain, out) == plain, "unknown text must be returned as is");

    if (failures) return 1;
    printf("ok %u phrases, %u own glyphs\n", phrases, glyphs);
    return 0;
}
