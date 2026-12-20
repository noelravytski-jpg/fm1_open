/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Host test of the band compositor with a modelled LCD. The browser simulator
 * finishes every transfer at once, so it cannot show how long a repaint takes.
 * tests/screen-paint.test.js cuts the real code out of the screen source into
 * paint_under_test.inc. Arguments: SPI kHz, microseconds to draw one band. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fm1.h"

static struct { unsigned shown_page; } saved_cache, band_cache, *cache = &saved_cache;
static void draw_page(const struct fm1_ble_status *ble);
#include "paint_under_test.inc"

enum { PASS_US = 10040 };
static unsigned long now_us, dma_end, khz, draw_us, waited;
static unsigned draws, submits, fail_next;
static uint16_t panel[240 * 240], *borrowed;
static unsigned bx, by, bw, bh;

static void check(int ok, const char *what) { if (!ok) { printf("FAIL %s\n", what); exit(1); } }
static uint16_t want(unsigned x, unsigned y) { return (uint16_t)(x / 10 * 7 + y / 6 * 301 + 1); }
static void finish(void)
{
    for (unsigned r = 0; borrowed && r < bh; ++r) memcpy(panel + (by + r) * 240 + bx, borrowed + r * bw, bw * 2);
    borrowed = NULL;
}
uint32_t fm1_millis(void) { return (uint32_t)(now_us / 1000); }
int fm1_screen_pending(void)
{
    if (!borrowed) return 0;
    if (fail_next) { fail_next = 0; borrowed = NULL; return -2; }
    if (now_us >= dma_end) { finish(); return 0; }
    now_us += 5; waited += 5;
    return 1;
}
int fm1_screen_submit(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t *pixels, size_t count)
{
    check(!borrowed, "submit while the LCD is busy");
    check(w && x + w <= 240 && y + h <= 240 && count == w * h && count <= FM1_SCREEN_DMA_PIXELS, "band size");
    borrowed = pixels; bx = x; by = y; bw = w; bh = h;
    dma_end = now_us + w * h * 16UL * 1000 / khz;
    ++submits;
    return 0;
}
static void draw_page(const struct fm1_ble_status *ble)
{
    (void)ble;
    check(!borrowed, "drawing into a borrowed buffer");
    for (unsigned y = 0; y < 240; y += 6)
        for (unsigned x = 0; x < 240; x += 10) paint_fill(x, y, 10, 6, want(x, y));
    now_us += draw_us; ++draws;
}
static int dirty(void)
{
    for (unsigned b = 0; b < PAINT_BANDS; ++b) if (paint_left[b] < paint_right[b]) return 1;
    return 0;
}
static unsigned long longest;
/* Passes start on the timer, as on the device. Returns the passes used. */
static unsigned repaint(void)
{
    unsigned passes = 0;
    unsigned long tick = now_us;
    for (; dirty(); ++passes) {
        check(passes < 100, "repaint never ends");
        if (now_us < tick) now_us = tick;
        unsigned long start = now_us;
        paint_flush();
        if (now_us - start > longest) longest = now_us - start;
        tick += PASS_US;
    }
    return passes;
}
int main(int argc, char **argv)
{
    check(argc == 3, "arguments");
    khz = strtoul(argv[1], NULL, 10); draw_us = strtoul(argv[2], NULL, 10);
    memset(paint_left, FM1_SCREEN_WIDTH, sizeof paint_left);
    now_us = 5000;
    paint_mark(0, 0, 240, 240);
    unsigned long start = now_us;
    unsigned passes = repaint();
    unsigned long took = dma_end - start;
    now_us = dma_end; check(fm1_screen_pending() == 0, "last band");
    for (unsigned y = 0; y < 240; ++y)
        for (unsigned x = 0; x < 240; ++x) check(panel[y * 240 + x] == want(x / 10 * 10, y / 6 * 6), "pixels");

    /* An idle screen neither draws nor waits. */
    unsigned long before = now_us; unsigned drawn = draws;
    now_us += PASS_US; before = now_us; paint_flush();
    check(now_us == before && draws == drawn, "idle pass does no work");

    /* A small change is sent in the pass that finds it. */
    paint_mark(100, 100, 20, 8); check(repaint() == 1, "small change in one pass");

    /* A stopped transfer asks for the whole page again. */
    saved_cache.shown_page = 1; fail_next = 1; now_us += 100; paint_flush();
    check(saved_cache.shown_page == ~0U, "transport error repaints the page");
    printf("rows=%u passes=%u ms=%.1f longest_pass_ms=%.1f waited_ms=%.1f\n",
           (unsigned)PAINT_ROWS, passes, took / 1000.0, longest / 1000.0, waited / 1000.0);
    return 0;
}
