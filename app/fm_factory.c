/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "fm_patch.h"
#ifdef FM1_LANG_UK
#include "fm_factory_uk.inc"
#else
#include "fm_factory.inc"
#endif

/* Expand once during startup, before the audio owners are running. MIDI
 * program changes then read SRAM without decompression or heap allocation. */
static uint8_t factory_raw[FM1_FM_PROGRAMS * 128];
static unsigned factory_ready;
#ifdef FM1_LANG_UK
/* Range decoder of the denser bank; tools/Generate-Factory-DX7.mjs encodes it.
 * Every voice field learns its own bit tree: 17 shared by the operators, 26 global. */
enum { FIELDS = 43, HALF = 1024 };

static uint16_t factory_probability[FIELDS][128];

static FM1_DSP_CODE void factory_init(void)
{
    if (factory_ready)
        return;
    const uint8_t *in = factory_packed;
    uint32_t range = ~0U, code = 0;
    for (unsigned i = 0; i < FIELDS * 128; ++i)
        factory_probability[i >> 7][i & 127U] = HALF;
    for (unsigned i = 0; i < 4; ++i)
        code = code << 8 | *in++;
    for (unsigned i = 0; i < sizeof factory_raw; ++i) {
        unsigned field = i & 127U, node = 1;
        uint16_t *tree = factory_probability[field < 102 ? field % 17 : field - 85];
        while (node < 128) {
            unsigned p = tree[node];
            uint32_t bound = (range >> 11) * p;
            if (code < bound) {
                range = bound;
                tree[node] = (uint16_t)(p + ((2 * HALF - p) >> 3));
                node *= 2;
            } else {
                code -= bound;
                range -= bound;
                tree[node] = (uint16_t)(p - (p >> 3));
                node = node * 2 + 1;
            }
            while (range < (1U << 24)) {
                range <<= 8;
                code = code << 8 | *in++;
            }
        }
        factory_raw[i] = (uint8_t)(node & 127U);
    }
    factory_ready = 1;
}
#else
static FM1_DSP_CODE void factory_init(void)
{
    if (factory_ready)
        return;
    uint8_t *out = factory_raw;
    for (unsigned at = 0; at < sizeof factory_packed;) {
        unsigned token = factory_packed[at++];
        if (token < 128)
            *out++ = (uint8_t)token;
        else {
            unsigned low = factory_packed[at++], distance = low & 127U;
            if (low & 128U)
                distance |= (unsigned)factory_packed[at++] << 7;
            for (unsigned n = token - 128 + 3; n; --n) {
                *out = out[-(int)distance];
                ++out;
            }
        }
    }
    factory_ready = 1;
}
#endif
FM1_DSP_CODE const uint8_t *groove_fm_factory_raw(unsigned program)
{
    factory_init();
    return factory_raw + (program % FM1_FM_PROGRAMS) * 128;
}

FM1_DSP_CODE void groove_fm_factory(uint8_t p[156], unsigned program)
{
    groove_fm_unpack(p, groove_fm_factory_raw(program));
}
