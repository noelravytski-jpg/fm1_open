/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Ukrainian screen text: UTF-8 decoding and Ukrainian capitals for the 5x7
 * LCD font. Twelve capitals reuse the Latin glyph of the same shape; the rest
 * have their own columns below. Lowercase letters draw as capitals, like Latin. */
#ifndef FM1_TEXT_UK_H
#define FM1_TEXT_UK_H
#include <stdint.h>
#include <string.h>

/* Five columns per glyph, bit 0 at the top, sorted by code point. */
static const struct cyrillic_glyph { uint16_t code; uint8_t columns[5]; } cyrillic_glyphs[] = {
    {0x0404, {0x3e, 0x49, 0x49, 0x49, 0x22}}, /* Є */
    {0x0407, {0x00, 0x45, 0x7c, 0x45, 0x00}}, /* Ї */
    {0x0411, {0x7f, 0x49, 0x49, 0x49, 0x31}}, /* Б */
    {0x0413, {0x7f, 0x01, 0x01, 0x01, 0x01}}, /* Г */
    {0x0414, {0x60, 0x3f, 0x21, 0x3f, 0x60}}, /* Д */
    {0x0416, {0x63, 0x14, 0x7f, 0x14, 0x63}}, /* Ж */
    {0x0417, {0x22, 0x41, 0x49, 0x49, 0x36}}, /* З */
    {0x0418, {0x7f, 0x10, 0x08, 0x04, 0x7f}}, /* И */
    {0x0419, {0x7e, 0x10, 0x09, 0x04, 0x7e}}, /* Й */
    {0x041B, {0x40, 0x3e, 0x01, 0x01, 0x7f}}, /* Л */
    {0x041F, {0x7f, 0x01, 0x01, 0x01, 0x7f}}, /* П */
    {0x0423, {0x27, 0x48, 0x48, 0x48, 0x3f}}, /* У */
    {0x0424, {0x0c, 0x12, 0x7f, 0x12, 0x0c}}, /* Ф */
    {0x0426, {0x3f, 0x20, 0x20, 0x3f, 0x60}}, /* Ц */
    {0x0427, {0x07, 0x08, 0x08, 0x08, 0x7f}}, /* Ч */
    {0x0428, {0x7f, 0x40, 0x7f, 0x40, 0x7f}}, /* Ш */
    {0x0429, {0x3f, 0x20, 0x3f, 0x20, 0x7f}}, /* Щ */
    {0x042C, {0x7f, 0x48, 0x48, 0x48, 0x30}}, /* Ь */
    {0x042E, {0x7f, 0x08, 0x3e, 0x41, 0x3e}}, /* Ю */
    {0x042F, {0x46, 0x29, 0x19, 0x09, 0x7f}}, /* Я */
    {0x0490, {0x7e, 0x02, 0x02, 0x02, 0x03}}, /* Ґ */
};
/* Capitals drawn with the Latin glyph of the same shape. */
static const struct { uint16_t code; char latin; } cyrillic_latin[] = {
    {0x0406, 'I'}, {0x0410, 'A'}, {0x0412, 'B'}, {0x0415, 'E'}, {0x041A, 'K'}, {0x041C, 'M'},
    {0x041D, 'H'}, {0x041E, 'O'}, {0x0420, 'P'}, {0x0421, 'C'}, {0x0422, 'T'}, {0x0425, 'X'}};

/* Next code point of a UTF-8 string; malformed bytes read as '?'. */
static unsigned utf8_next(const char **text)
{
    const uint8_t *s = (const uint8_t *)*text;
    unsigned c = s[0];
    if (c < 0x80) { *text += 1; return c; }
    if ((c & 0xe0) == 0xc0 && (s[1] & 0xc0) == 0x80) {
        *text += 2;
        return ((c & 0x1fU) << 6) | (s[1] & 0x3fU);
    }
    if ((c & 0xf0) == 0xe0 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80) {
        *text += 3;
        return ((c & 0x0fU) << 12) | ((s[1] & 0x3fU) << 6) | (s[2] & 0x3fU);
    }
    *text += 1;
    return '?';
}

/* Characters, not bytes: one LCD cell each. */
static unsigned utf8_length(const char *s)
{
    unsigned n = 0;
    while (*s) { utf8_next(&s); ++n; }
    return n;
}

static unsigned cyrillic_upper(unsigned c)
{
    if (c >= 0x0430 && c <= 0x044f) return c - 0x20;
    if (c >= 0x0450 && c <= 0x045f) return c - 0x50;
    if (c == 0x0491) return 0x0490;
    return c;
}

/* Glyph columns for a Ukrainian letter, or NULL. `latin` is the screen font
 * table: digits 0-9 followed by A-Z. */
static const uint8_t *cyrillic_columns(unsigned c, const uint8_t latin[][5])
{
    c = cyrillic_upper(c);
    for (unsigned i = 0; i < sizeof cyrillic_latin / sizeof cyrillic_latin[0]; ++i)
        if (cyrillic_latin[i].code == c) return latin[10 + cyrillic_latin[i].latin - 'A'];
    for (unsigned i = 0; i < sizeof cyrillic_glyphs / sizeof cyrillic_glyphs[0]; ++i)
        if (cyrillic_glyphs[i].code == c) return cyrillic_glyphs[i].columns;
    return NULL;
}

#if FM1_LANG_UK
/* English screen text -> Ukrainian, sorted by strcmp for binary search.
 * Generated from tools/screen_uk.json by tools/gen-screen-uk.js. */
struct screen_phrase { const char *en, *uk; };
static const struct screen_phrase screen_uk[] = {
#include "screen_uk.inc"
};

static int screen_has_digit(const char *s)
{
    for (; *s; ++s) if (*s >= '0' && *s <= '9') return 1;
    return 0;
}

/* Ukrainian for a whole screen string. A string built from a phrase and a
 * number ("LEN 16", "SCANNING 4S") keeps the number after the translated
 * phrase. Anything else is returned unchanged. */
static const char *screen_translate(const char *s, char out[64])
{
    unsigned low = 0, high = sizeof screen_uk / sizeof screen_uk[0];
    while (low < high) {
        unsigned mid = (low + high) / 2;
        int order = strcmp(screen_uk[mid].en, s);
        if (!order) return screen_uk[mid].uk;
        if (order < 0) low = mid + 1; else high = mid;
    }
    if (!screen_has_digit(s)) return s;
    /* Every phrase that is a prefix of s sorts before s: walk back from it. */
    while (low-- > 0 && screen_uk[low].en[0] == s[0]) {
        size_t n = strlen(screen_uk[low].en);
        if (strncmp(screen_uk[low].en, s, n) || (s[n] != ' ' && screen_uk[low].en[n - 1] != ' '))
            continue;
        size_t a = strlen(screen_uk[low].uk), b = strlen(s + n);
        if (a + b >= 64) return s;
        memcpy(out, screen_uk[low].uk, a);
        memcpy(out + a, s + n, b + 1);
        return out;
    }
    return s;
}
#endif
#endif
