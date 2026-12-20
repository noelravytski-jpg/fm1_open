/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#ifndef FM1_FM_PATCH_H
#define FM1_FM_PATCH_H
#include "engine.h"

enum { FM1_FM_PROGRAMS = 128, FM1_FM_FACTORY_PROGRAMS = 16 };

/* Expanded patch, one value per byte: six operators (OP6 first), the pitch
 * envelope, the settings of the voice, its name and the operator mask. */
enum { FM_OPERATORS = 6, OP_BYTES = 21, PATCH_BYTES = 156 };

/* One operator. */
enum {
    OP_RATES = 0,  /* four envelope rates */
    OP_LEVELS = 4, /* four envelope levels */
    OP_BREAKPOINT = 8,
    OP_LEFT_DEPTH = 9,
    OP_RIGHT_DEPTH = 10,
    OP_LEFT_CURVE = 11,
    OP_RIGHT_CURVE = 12,
    OP_RATE_SCALING = 13,
    OP_AMP_SENSITIVITY = 14,
    OP_VELOCITY = 15,
    OP_LEVEL = 16,
    OP_FIXED = 17, /* 0 ratio, 1 fixed frequency */
    OP_COARSE = 18,
    OP_FINE = 19,
    OP_DETUNE = 20
};

enum {
    PATCH_PITCH_ENV = 126, /* four rates, then four levels */
    PATCH_PITCH_LEVELS = 130,
    PATCH_ALGORITHM = 134,
    PATCH_FEEDBACK = 135,
    PATCH_OSC_SYNC = 136,
    PATCH_LFO_SPEED = 137,
    PATCH_LFO_DELAY = 138,
    PATCH_LFO_PITCH_DEPTH = 139,
    PATCH_LFO_AMP_DEPTH = 140,
    PATCH_LFO_SYNC = 141,
    PATCH_LFO_WAVE = 142,
    PATCH_PITCH_SENSITIVITY = 143,
    PATCH_TRANSPOSE = 144,
    PATCH_NAME = 145, /* also the number of editable parameters, all before it */
    PATCH_NAME_LENGTH = 10,
    PATCH_OPERATORS = 155, /* mask of sounding operators; not part of VMEM */
    ALL_OPERATORS = 63
};

/* Expanded DX7 voices; MIDI programs 0..127, panel positions 1..128. */
FM1_DSP_CODE void groove_fm_program(uint8_t patch[156], unsigned program);
/* Original V15 factory bank. Demo projects keep their separate recipe patches. */
FM1_DSP_CODE void groove_fm_factory(uint8_t patch[156], unsigned program);
FM1_DSP_CODE const uint8_t *groove_fm_factory_raw(unsigned program);
FM1_DSP_CODE void groove_fm_unpack(uint8_t patch[156], const uint8_t vmem[128]);
void groove_fm_pack(uint8_t vmem[128], const uint8_t patch[156]);
void groove_fm_library_init(void);
unsigned groove_fm_library_available(void);
int groove_fm_library_recover(void);
int groove_fm_library_read(unsigned bank, uint8_t vmem[4096]);
int groove_fm_library_write(unsigned bank, const uint8_t vmem[4096]);
#endif
