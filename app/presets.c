/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "instrument.h"
#include "fm_patch.h"
#include "drum808.h"
#include "sampledrum.h"
#include <string.h>

/* FM1 arrangements. Small musical recipes expand into the normal
 * editable project format, avoiding sixteen 4 KiB images in program Flash.
 * No random generation, engine allocation or live-state changes happen here.
 * Notes are MIDI pitches; masks read from bit 0 (the first sixteenth note).
 * Unused tracks stay empty, muted, and use the small PSG engine. */

/* What a part plays. BEAT is a full kit, PERC leaves out the kick. */
enum { KEYS, BASS, ARP, LEAD, PAD, BEAT, PERC, STAB };

/* Factory FM voices, the tone of an FM part. */
enum {
    ELECTRIC,
    BELL,
    ORGAN,
    ROUND_BASS,
    WARM_PAD,
    REED,
    SOFT_EP,
    CLAV,
    GUITAR,
    MARIMBA,
    VIBES,
    BRASS,
    STRINGS,
    SUB_BASS,
    METAL,
    SOFT_LEAD
};

enum { BARS = 4, BAR_STEPS = 16, PATTERNS = 8, MOTIFS = 6 };

/* groove_step.drums of a melodic cell: chord, then gate and tie. */
enum { GATE_SHIFT = 5, TIE_SHIFT = 12, GATE_FULL = 15 };

/* Chord numbers are table entries + 1; two entries are replaced below. */
enum { CHORD_MAJOR = 1, CHORD_MINOR = 2, OPEN_CHORD_ENTRY = 12, CHORD_OPEN_MAJOR = 13 };

/* Sampler pads used here. For the 808 the same bits are D8_ parts. */
enum { PAD_SNARE = 1, PAD_RIM = 2, PAD_TOM = 4, PAD_CLOSED_HAT = 6, PAD_OPEN_HAT = 7 };

/* Rows of beats[][]. */
enum { HIT_KICK, HIT_BACKBEAT, HIT_CLOSED_HAT, HIT_OPEN_HAT, HIT_PERCUSSION, HITS };

enum { EFFECT_REVERB_DECAY, EFFECT_DELAY_TIME, EFFECT_DELAY_FEEDBACK, EFFECT_LEVEL };

enum { PRESET_SENDS = 209 }; /* groove_preset.data: reverb low, delay high nibble */

struct part {
    uint8_t source : 3, role : 3;
    uint8_t tone, level, sends; /* tone: FM voice, or row of the source's own table */
};

struct scene {
    char name[13];
    uint8_t bpm, root, minor, swing; /* root: MIDI note of the bass */
    uint8_t rhythm, motif, count;    /* row of beats[], row of melodies[], parts in use */
    uint8_t decay, delay_steps, feedback, fx_level;
    struct part part[5];
};

/* One macro per sound source: tone, role, level, reverb and delay sends (0..15). */
#define FM(tone, role, level, rev, dly) {GROOVE_DX7, role, tone, level, rev + 16 * dly}
#define ACID(tone, role, level, rev, dly) {GROOVE_303, role, tone, level, rev + 16 * dly}
#define CHIP(tone, role, level, rev, dly) {GROOVE_PSG, role, tone, level, rev + 16 * dly}
#define PLUCK(tone, role, level, rev, dly) {GROOVE_PLUCK, role, tone, level, rev + 16 * dly}
#define DRUMS(level) {GROOVE_808, BEAT, 0, level, 0}
#define SAMPLER(role, level) {GROOVE_SAMPLE, role, 0, level, 1}

/* Sixteen genre sketches. Sends are intentional per part: bass stays
 * dry, keys get a small room, sparse leads and arps get tempo-related echoes.
 * delay_steps counts sixteenths at the scene's initial tempo. */
static const struct scene scenes[GROOVE_FACTORY_PROJECTS] = {
    {.name = "NEON KEYS",
     .bpm = 104,
     .root = 45,
     .minor = 1,
     .swing = 8,
     .rhythm = 0,
     .motif = 0,
     .count = 4,
     .decay = 64,
     .delay_steps = 2,
     .feedback = 34,
     .fx_level = 76,
     .part = {FM(ELECTRIC, KEYS, 96, 4, 1), FM(ROUND_BASS, BASS, 92, 0, 0), PLUCK(0, ARP, 76, 3, 3),
              SAMPLER(BEAT, 82)}},
    {.name = "ACID ALLEY",
     .bpm = 130,
     .root = 38,
     .minor = 1,
     .swing = 0,
     .rhythm = 1,
     .motif = 1,
     .count = 3,
     .decay = 38,
     .delay_steps = 2,
     .feedback = 42,
     .fx_level = 68,
     .part = {ACID(1, BASS, 42, 0, 1), DRUMS(86), FM(SOFT_LEAD, LEAD, 77, 2, 4)}},
    {.name = "VELVET DUSK",
     .bpm = 82,
     .root = 41,
     .minor = 1,
     .swing = 18,
     .rhythm = 2,
     .motif = 2,
     .count = 4,
     .decay = 72,
     .delay_steps = 1,
     .feedback = 28,
     .fx_level = 78,
     .part = {FM(SOFT_EP, KEYS, 102, 5, 0), FM(SUB_BASS, BASS, 92, 0, 0), SAMPLER(BEAT, 76),
              FM(VIBES, LEAD, 76, 4, 3)}},
    {.name = "GLASS TIDE",
     .bpm = 72,
     .root = 38,
     .minor = 0,
     .swing = 0,
     .rhythm = 0,
     .motif = 3,
     .count = 3,
     .decay = 98,
     .delay_steps = 1,
     .feedback = 52,
     .fx_level = 94,
     .part = {FM(BELL, LEAD, 94, 7, 5), PLUCK(1, ARP, 85, 7, 4), FM(WARM_PAD, PAD, 89, 7, 0)}},
    {.name = "CHIP PARADE",
     .bpm = 142,
     .root = 36,
     .minor = 0,
     .swing = 0,
     .rhythm = 3,
     .motif = 4,
     .count = 4,
     .decay = 40,
     .delay_steps = 2,
     .feedback = 24,
     .fx_level = 66,
     .part = {CHIP(0, LEAD, 64, 2, 2), CHIP(1, BASS, 80, 0, 0), DRUMS(76),
              FM(MARIMBA, ARP, 76, 2, 1)}},
    {.name = "WOODLAND",
     .bpm = 96,
     .root = 43,
     .minor = 0,
     .swing = 5,
     .rhythm = 4,
     .motif = 5,
     .count = 4,
     .decay = 68,
     .delay_steps = 1,
     .feedback = 30,
     .fx_level = 82,
     .part = {PLUCK(0, KEYS, 105, 5, 1), FM(REED, LEAD, 90, 5, 2), SAMPLER(PERC, 68),
              FM(ROUND_BASS, BASS, 87, 0, 0)}},
    {.name = "NIGHT DRIVE",
     .bpm = 116,
     .root = 36,
     .minor = 1,
     .swing = 0,
     .rhythm = 1,
     .motif = 0,
     .count = 4,
     .decay = 70,
     .delay_steps = 2,
     .feedback = 38,
     .fx_level = 76,
     .part = {FM(ROUND_BASS, BASS, 96, 0, 0), FM(STRINGS, PAD, 75, 5, 0), ACID(2, ARP, 28, 2, 3),
              DRUMS(84)}},
    {.name = "DUB HARBOUR",
     .bpm = 76,
     .root = 38,
     .minor = 1,
     .swing = 10,
     .rhythm = 5,
     .motif = 2,
     .count = 4,
     .decay = 74,
     .delay_steps = 1,
     .feedback = 70,
     .fx_level = 84,
     .part = {FM(SUB_BASS, BASS, 99, 0, 0), FM(ORGAN, STAB, 84, 4, 6), DRUMS(82),
              PLUCK(1, LEAD, 74, 3, 5)}},
    {.name = "METRO FUNK",
     .bpm = 112,
     .root = 40,
     .minor = 1,
     .swing = 12,
     .rhythm = 6,
     .motif = 5,
     .count = 4,
     .decay = 42,
     .delay_steps = 1,
     .feedback = 24,
     .fx_level = 68,
     .part = {FM(CLAV, STAB, 97, 2, 0), ACID(0, BASS, 37, 0, 0), SAMPLER(BEAT, 83),
              FM(BRASS, LEAD, 73, 3, 1)}},
    {.name = "ORBIT BELLS",
     .bpm = 92,
     .root = 45,
     .minor = 1,
     .swing = 0,
     .rhythm = 3,
     .motif = 3,
     .count = 4,
     .decay = 86,
     .delay_steps = 2,
     .feedback = 48,
     .fx_level = 78,
     .part = {FM(BELL, LEAD, 83, 5, 4), FM(MARIMBA, ARP, 68, 3, 2), FM(SUB_BASS, BASS, 82, 0, 0),
              DRUMS(72)}},
    {.name = "DESERT STEP",
     .bpm = 108,
     .root = 38,
     .minor = 1,
     .swing = 8,
     .rhythm = 7,
     .motif = 1,
     .count = 4,
     .decay = 62,
     .delay_steps = 2,
     .feedback = 35,
     .fx_level = 76,
     .part = {PLUCK(2, LEAD, 87, 4, 3), ACID(3, BASS, 37, 0, 0), DRUMS(79),
              FM(REED, PAD, 60, 4, 0)}},
    {.name = "SOFT CURRENT",
     .bpm = 88,
     .root = 41,
     .minor = 0,
     .swing = 10,
     .rhythm = 2,
     .motif = 2,
     .count = 4,
     .decay = 62,
     .delay_steps = 1,
     .feedback = 27,
     .fx_level = 76,
     .part = {FM(SOFT_EP, KEYS, 103, 4, 0), FM(ROUND_BASS, BASS, 86, 0, 0), SAMPLER(PERC, 65),
              FM(GUITAR, LEAD, 81, 3, 2)}},
    {.name = "BROKEN GRID",
     .bpm = 134,
     .root = 36,
     .minor = 1,
     .swing = 6,
     .rhythm = 6,
     .motif = 4,
     .count = 4,
     .decay = 46,
     .delay_steps = 2,
     .feedback = 42,
     .fx_level = 70,
     .part = {ACID(2, BASS, 38, 0, 1), FM(ORGAN, STAB, 78, 2, 3), SAMPLER(BEAT, 82),
              FM(METAL, LEAD, 65, 3, 4)}},
    {.name = "SUNRISE POP",
     .bpm = 122,
     .root = 43,
     .minor = 0,
     .swing = 0,
     .rhythm = 0,
     .motif = 5,
     .count = 5,
     .decay = 68,
     .delay_steps = 2,
     .feedback = 32,
     .fx_level = 76,
     .part = {FM(WARM_PAD, PAD, 72, 5, 0), FM(ROUND_BASS, BASS, 91, 0, 0), PLUCK(0, ARP, 75, 3, 3),
              SAMPLER(BEAT, 84), FM(SOFT_LEAD, LEAD, 82, 3, 2)}},
    {.name = "MINIMAL ROOM",
     .bpm = 124,
     .root = 45,
     .minor = 1,
     .swing = 4,
     .rhythm = 1,
     .motif = 1,
     .count = 3,
     .decay = 46,
     .delay_steps = 2,
     .feedback = 45,
     .fx_level = 72,
     .part = {ACID(1, BASS, 39, 0, 1), DRUMS(89), FM(CLAV, STAB, 70, 2, 4)}},
    {.name = "AFTERGLOW",
     .bpm = 68,
     .root = 36,
     .minor = 0,
     .swing = 0,
     .rhythm = 0,
     .motif = 3,
     .count = 2,
     .decay = 90,
     .delay_steps = 1,
     .feedback = 42,
     .fx_level = 80,
     .part = {FM(SOFT_EP, KEYS, 108, 5, 1), FM(VIBES, LEAD, 90, 6, 3)}}};
#undef FM
#undef ACID
#undef CHIP
#undef PLUCK
#undef DRUMS
#undef SAMPLER

/* Kick, backbeat, closed hat, open hat and a small percussion response. */
static const uint16_t beats[PATTERNS][HITS] = {
    {0x0101, 0x1010, 0x5555, 0x4000, 0x0080}, {0x1111, 0x1010, 0x4444, 0x0400, 0x8000},
    {0x0401, 0x1010, 0x4545, 0x0000, 0x8000}, {0x0141, 0x1010, 0x5555, 0x4000, 0x0080},
    {0x0101, 0x1010, 0x0505, 0x0000, 0x4400}, {0x0100, 0x0100, 0x5555, 0x0000, 0x4080},
    {0x0841, 0x1010, 0x5555, 0x4000, 0x0080}, {0x0409, 0x1010, 0x4545, 0x0400, 0x2080}};
/* Bass steps and melody of each motif. Melody numbers are scale
 * degrees, -1 is a rest. */
static const uint16_t bass_masks[MOTIFS] = {0x1525, 0x6d6b, 0x0501, 0x1101, 0x5555, 0x4929};
static const int8_t melodies[MOTIFS][BAR_STEPS] = {
    {0, -1, 2, -1, 4, -1, 2, 1, 0, -1, 4, -1, 5, 4, 2, -1},
    {0, 0, -1, 4, 0, -1, 2, 0, 5, -1, 4, 2, -1, 0, 2, -1},
    {-1, -1, 2, -1, 4, -1, -1, 2, -1, 1, -1, -1, 0, -1, -1, -1},
    {4, -1, -1, -1, 2, -1, 1, -1, 0, -1, -1, 2, 5, -1, -1, -1},
    {0, 2, 4, 5, 4, -1, 2, -1, 1, 2, 4, -1, 5, 4, 2, -1},
    {-1, 0, -1, 2, -1, 4, 2, -1, 5, -1, 4, 2, -1, 1, 0, -1}};

/* Chord root of a bar. Even and odd motifs use different progressions. */
static unsigned bar_root(const struct scene *s, unsigned bar)
{
    static const uint8_t progression[4][BARS] = {
        {0, 7, 9, 5}, {0, 8, 3, 10}, {0, 9, 2, 7}, {0, 5, 8, 7}};
    return s->root + progression[s->minor + 2 * (s->motif & 1U)][bar];
}

/* Whether that bar's chord is minor. */
static unsigned bar_minor(const struct scene *s, unsigned bar)
{
    static const uint8_t quality[4][BARS] = {
        {0, 0, 1, 0}, {1, 0, 0, 0}, {0, 1, 1, 0}, {1, 1, 0, 0}};
    return quality[s->minor + 2 * (s->motif & 1U)][bar];
}

static FM1_DSP_DATA const char fm_names[FM1_FM_FACTORY_PROGRAMS][11] = {
    "NEON KEYS ", "ORBIT BELL", "SOFT ORGAN", "ROUND BASS", "WARM AIR  ", "WOOD REED ",
    "SOFT EP   ", "DRY CLAV  ", "FM GUITAR ", "MARIMBA   ", "VIBES     ", "SOFT BRASS",
    "FM STRINGS", "SUB BASS  ", "METAL HIT ", "SOFT LEAD "};

/* Three independently voiced operator pairs: body, colour and transient.
 * Unequal carrier levels avoid three identical full-level voices stacking.
 * Pack recipe fields without changing the serialized patch layout. */
struct fm_pair {
    uint8_t level, coarse : 2, detune : 4; /* carrier; detune 7 is centred */
    uint8_t mod, ratio, fine, decay, body; /* modulator: level, frequency, envelope */
};

_Static_assert(sizeof(struct part) == 4 && sizeof(struct fm_pair) == 7, "compact recipes");

struct fm_voice {
    uint8_t attack, decay, settle, release, body, sustain, mod_attack, mod_release, feedback;
    struct fm_pair pair[3];
};

/* Each pair: {level, coarse, detune, mod, ratio, fine, decay, body}. */
static FM1_DSP_DATA const struct fm_voice voices[FM1_FM_FACTORY_PROGRAMS] = {
    [ELECTRIC] = {.attack = 96,
                  .decay = 52,
                  .settle = 30,
                  .release = 62,
                  .body = 84,
                  .sustain = 0,
                  .mod_attack = 99,
                  .mod_release = 66,
                  .feedback = 0,
                  .pair = {{98, 1, 7, 54, 1, 0, 65, 38},
                           {91, 1, 8, 60, 1, 0, 57, 58},
                           {79, 1, 6, 48, 7, 0, 80, 0}}},
    [BELL] = {.attack = 99,
              .decay = 50,
              .settle = 28,
              .release = 53,
              .body = 70,
              .sustain = 0,
              .mod_attack = 99,
              .mod_release = 62,
              .feedback = 0,
              .pair = {{96, 1, 7, 58, 3, 50, 59, 0},
                       {82, 2, 7, 48, 7, 0, 68, 0},
                       {69, 3, 7, 35, 11, 0, 80, 0}}},
    [ORGAN] = {.attack = 95,
               .decay = 65,
               .settle = 45,
               .release = 78,
               .body = 99,
               .sustain = 99,
               .mod_attack = 95,
               .mod_release = 78,
               .feedback = 0,
               .pair = {{90, 1, 7, 0, 1, 0, 65, 0},
                        {87, 2, 7, 0, 1, 0, 65, 0},
                        {74, 3, 7, 0, 1, 0, 65, 0}}},
    [ROUND_BASS] = {.attack = 97,
                    .decay = 72,
                    .settle = 46,
                    .release = 82,
                    .body = 91,
                    .sustain = 84,
                    .mod_attack = 99,
                    .mod_release = 86,
                    .feedback = 0,
                    .pair = {{99, 1, 7, 42, 1, 0, 76, 32},
                             {74, 2, 7, 32, 1, 0, 82, 20},
                             {0, 1, 7, 0, 1, 0, 80, 0}}},
    [WARM_PAD] = {.attack = 53,
                  .decay = 47,
                  .settle = 36,
                  .release = 52,
                  .body = 96,
                  .sustain = 92,
                  .mod_attack = 49,
                  .mod_release = 55,
                  .feedback = 0,
                  .pair = {{90, 1, 5, 42, 1, 0, 55, 82},
                           {84, 1, 9, 34, 2, 0, 53, 76},
                           {73, 2, 7, 27, 1, 0, 52, 78}}},
    [REED] = {.attack = 84,
              .decay = 61,
              .settle = 46,
              .release = 72,
              .body = 94,
              .sustain = 89,
              .mod_attack = 78,
              .mod_release = 77,
              .feedback = 1,
              .pair = {{95, 1, 7, 61, 2, 0, 63, 86},
                       {82, 1, 8, 38, 1, 0, 68, 75},
                       {70, 3, 7, 29, 1, 0, 72, 60}}},
    [SOFT_EP] = {.attack = 94,
                 .decay = 49,
                 .settle = 28,
                 .release = 60,
                 .body = 86,
                 .sustain = 0,
                 .mod_attack = 96,
                 .mod_release = 64,
                 .feedback = 0,
                 .pair = {{98, 1, 7, 44, 1, 0, 60, 35},
                          {86, 1, 8, 38, 3, 0, 66, 20},
                          {72, 2, 6, 31, 1, 0, 72, 0}}},
    [CLAV] = {.attack = 99,
              .decay = 75,
              .settle = 47,
              .release = 80,
              .body = 42,
              .sustain = 0,
              .mod_attack = 99,
              .mod_release = 83,
              .feedback = 1,
              .pair = {{96, 1, 7, 67, 1, 0, 82, 18},
                       {81, 2, 7, 55, 2, 0, 86, 0},
                       {0, 1, 7, 0, 1, 0, 80, 0}}},
    [GUITAR] = {.attack = 97,
                .decay = 57,
                .settle = 32,
                .release = 66,
                .body = 69,
                .sustain = 0,
                .mod_attack = 99,
                .mod_release = 74,
                .feedback = 0,
                .pair = {{97, 1, 7, 55, 1, 0, 72, 18},
                         {83, 2, 7, 46, 3, 0, 81, 0},
                         {66, 3, 7, 38, 5, 0, 85, 0}}},
    [MARIMBA] = {.attack = 99,
                 .decay = 67,
                 .settle = 37,
                 .release = 72,
                 .body = 34,
                 .sustain = 0,
                 .mod_attack = 99,
                 .mod_release = 81,
                 .feedback = 0,
                 .pair = {{98, 1, 7, 60, 3, 0, 85, 0},
                          {74, 2, 7, 46, 5, 0, 88, 0},
                          {58, 3, 7, 32, 7, 0, 91, 0}}},
    [VIBES] = {.attack = 98,
               .decay = 52,
               .settle = 25,
               .release = 55,
               .body = 78,
               .sustain = 0,
               .mod_attack = 99,
               .mod_release = 65,
               .feedback = 0,
               .pair = {{94, 1, 7, 56, 4, 0, 76, 0},
                        {76, 2, 8, 39, 3, 0, 81, 0},
                        {66, 3, 6, 28, 2, 0, 84, 0}}},
    [BRASS] = {.attack = 81,
               .decay = 62,
               .settle = 42,
               .release = 72,
               .body = 96,
               .sustain = 90,
               .mod_attack = 67,
               .mod_release = 75,
               .feedback = 1,
               .pair = {{95, 1, 7, 67, 1, 0, 62, 90},
                        {84, 1, 8, 46, 1, 0, 65, 83},
                        {70, 2, 6, 40, 2, 0, 68, 75}}},
    [STRINGS] = {.attack = 61,
                 .decay = 48,
                 .settle = 39,
                 .release = 54,
                 .body = 96,
                 .sustain = 94,
                 .mod_attack = 57,
                 .mod_release = 58,
                 .feedback = 0,
                 .pair = {{89, 1, 5, 54, 1, 0, 55, 89},
                          {83, 1, 9, 36, 2, 0, 55, 83},
                          {72, 2, 7, 30, 4, 0, 58, 76}}},
    [SUB_BASS] = {.attack = 95,
                  .decay = 72,
                  .settle = 44,
                  .release = 84,
                  .body = 96,
                  .sustain = 94,
                  .mod_attack = 99,
                  .mod_release = 86,
                  .feedback = 0,
                  .pair = {{99, 1, 7, 0, 1, 0, 80, 0},
                           {0, 1, 7, 0, 1, 0, 80, 0},
                           {0, 1, 7, 0, 1, 0, 80, 0}}},
    [METAL] = {.attack = 99,
               .decay = 65,
               .settle = 40,
               .release = 72,
               .body = 48,
               .sustain = 0,
               .mod_attack = 99,
               .mod_release = 76,
               .feedback = 0,
               .pair = {{89, 1, 7, 65, 7, 31, 67, 0},
                        {70, 2, 7, 58, 11, 47, 73, 0},
                        {56, 3, 7, 48, 13, 79, 78, 0}}},
    [SOFT_LEAD] = {.attack = 88,
                   .decay = 60,
                   .settle = 40,
                   .release = 71,
                   .body = 96,
                   .sustain = 90,
                   .mod_attack = 82,
                   .mod_release = 75,
                   .feedback = 1,
                   .pair = {{96, 1, 7, 45, 1, 0, 65, 83},
                            {80, 1, 8, 31, 2, 0, 70, 72},
                            {71, 2, 6, 24, 1, 0, 74, 66}}}};

/* Expand a recipe into a DX7 patch. Odd operators are carriers. */
static void demo_voice(uint8_t p[PATCH_BYTES], unsigned tone)
{
    const struct fm_voice *sound = &voices[tone];
    memset(p, 0, PATCH_BYTES);
    memcpy(p + PATCH_NAME, fm_names[tone], 10);
    for (unsigned op = 0; op < FM_OPERATORS; ++op) {
        uint8_t *v = p + OP_BYTES * op;
        const struct fm_pair *pair = &sound->pair[op / 2];
        unsigned carrier = op & 1U;
        v[OP_RATES] = carrier ? sound->attack : sound->mod_attack;
        v[OP_RATES + 1] = carrier ? sound->decay : pair->decay;
        v[OP_RATES + 2] = sound->settle;
        v[OP_RATES + 3] = carrier ? sound->release : sound->mod_release;
        v[OP_LEVELS] = 99;
        v[OP_LEVELS + 1] = carrier ? sound->body : pair->body;
        v[OP_LEVELS + 2] = carrier ? sound->sustain : sound->sustain ? pair->body : 0;
        v[OP_BREAKPOINT] = 50;
        v[OP_RIGHT_DEPTH] = carrier ? 8 : 18;
        v[OP_RATE_SCALING] = 1;
        v[OP_VELOCITY] = carrier ? 2 : 4;
        v[OP_LEVEL] = carrier ? pair->level : pair->mod;
        v[OP_COARSE] = carrier ? pair->coarse : pair->ratio;
        v[OP_FINE] = carrier ? 0 : pair->fine;
        v[OP_DETUNE] = pair->detune;
        /* The organ is additive: six plain carriers, like drawbars. */
        if (tone == ORGAN) {
            static FM1_DSP_DATA const uint8_t levels[FM_OPERATORS] = {89, 77, 84, 68, 59, 52};
            static FM1_DSP_DATA const uint8_t ratios[FM_OPERATORS] = {1, 2, 3, 4, 6, 8};
            v[OP_LEVEL] = levels[op];
            v[OP_COARSE] = ratios[op];
            v[OP_FINE] = 0;
            v[OP_LEVELS + 1] = v[OP_LEVELS + 2] = 99;
            v[OP_VELOCITY] = 1;
            v[OP_DETUNE] = 7;
        }
    }
    /* Flat pitch envelope: fastest rates, centre levels. */
    for (unsigned i = PATCH_PITCH_ENV; i < PATCH_PITCH_LEVELS; ++i)
        p[i] = 99;
    for (unsigned i = PATCH_PITCH_LEVELS; i < PATCH_ALGORITHM; ++i)
        p[i] = 50;
    p[PATCH_ALGORITHM] = tone == ORGAN ? 31 : 4; /* counted from 0: algorithm 32 or 5 */
    p[PATCH_FEEDBACK] = sound->feedback;
    p[PATCH_OSC_SYNC] = 1;
    p[PATCH_LFO_SPEED] = 28;
    p[PATCH_LFO_DELAY] = 35;
    p[PATCH_LFO_SYNC] = 1;
    p[PATCH_LFO_WAVE] = 4; /* sine */
    /* Sustained voices get a slight vibrato. */
    if (tone == WARM_PAD || tone == STRINGS || tone == REED) {
        p[PATCH_LFO_PITCH_DEPTH] = 2;
        p[PATCH_PITCH_SENSITIVITY] = 2;
    }
    p[PATCH_TRANSPOSE] = 24; /* none */
    p[PATCH_OPERATORS] = ALL_OPERATORS;
}

/* Fill a track preset from a scene part. */
static void preset(struct groove_preset *p, const struct part *v)
{
    p->type = v->source;
    p->volume = v->level;
    p->modified = 1;
    p->controls.envelope[2] = 100; /* sustain */
    if (v->source == GROOVE_DX7) {
        demo_voice(p->data, v->tone);
        p->program = v->tone;
        p->modified = 0;
    } else if (v->source == GROOVE_303) {
        /* Rows are tones, columns the BASS303_ parameters. */
        static const uint8_t bass[4][BASS303_NPARAMS] = {
            {45, 24, 32, 52, 62, 0, 64, 96, 0, 1, 14, 5},
            {60, 66, 73, 56, 74, 0, 64, 94, 6, 1, 26, 10},
            {65, 44, 58, 39, 65, 0, 64, 92, 0, 1, 14, 8},
            {34, 18, 20, 62, 42, 1, 64, 100, 0, 1, 20, 5}};
        memcpy(p->data, bass[v->tone], BASS303_NPARAMS);
        p->program = p->data[BASS303_WAVE];
        p->controls.mono = 1;
    } else if (v->source == GROOVE_808) {
        /* Public D8_PRESET_BYTES format: selectors, then two parameter sets.
         * Sound selectors must match each set for a lossless store/load. */
        unsigned at = D8_NUM;
        for (unsigned variant = 0; variant < 2; ++variant)
            for (unsigned part = 0; part <= D8_NUM; ++part)
                for (int i = 0; i < drum808_nparams((int)part); ++i) {
                    const fm1_param_t *d = drum808_param((int)part, i);
                    static const uint8_t levels[D8_NUM] = {70, 52, 46, 42, 38, 36,
                                                           46, 28, 25, 30, 29};
                    static const uint8_t pans[D8_NUM] = {64, 64, 49, 64, 79, 54,
                                                         72, 80, 47, 77, 72};
                    unsigned value = d->def;
                    if (!strcmp(d->name, "Sound"))
                        value = variant;
                    if (part < D8_NUM) {
                        if (!strcmp(d->name, "Level"))
                            value = levels[part];
                        else if (!strcmp(d->name, "Pan"))
                            value = pans[part];
                        else if (!strcmp(d->name, "Rev"))
                            value = part == D8_SD || part == D8_CP ? 24 : 9;
                        else if (!strcmp(d->name, "Dly"))
                            value = part == D8_RS ? 12 : 0;
                        else if (!strcmp(d->name, "Decay") && part == D8_SD)
                            value = 84;
                    }
                    p->data[at++] = (uint8_t)value;
                }
    } else if (v->source == GROOVE_SAMPLE) {
        p->sampler_pads = SAMPLE_DRUM_PADS;
        for (unsigned pad = 0; pad < SAMPLE_DRUM_PADS; ++pad) {
            uint8_t *pot = p->data + pad * SAMPLE_DRUM_PARAMS;
            for (unsigned i = 0; i < SAMPLE_DRUM_PARAMS; ++i)
                pot[i] = sampledrum_param(i)->def;
            static const uint8_t levels[SAMPLE_DRUM_PADS] = {105, 83, 75, 83, 72, 73, 58, 62};
            pot[SAMPLE_DRUM_LEVEL] = levels[pad];
            pot[SAMPLE_DRUM_VELOCITY_LPF] = pad == 0 ? 12 : 30;
            if (pad == PAD_CLOSED_HAT || pad == PAD_OPEN_HAT)
                pot[SAMPLE_DRUM_CHOKE] = 1;
        }
    } else if (v->source == GROOVE_PLUCK) {
        /* Rows are tones: decay, brightness, tune, release. */
        static const uint8_t pluck[3][4] = {{88, 70, 24, 48}, {103, 52, 24, 66}, {79, 89, 24, 42}};
        memcpy(p->data, pluck[v->tone], 4);
    } else {
        /* PSG: mode, noise, tune (24 is centred), release. */
        p->program = p->data[0] = v->tone;
        p->data[1] = 16;
        p->data[2] = 24;
        p->data[3] = v->role == BASS ? 20 : 38;
    }
    p->data[PRESET_SENDS] = v->sends;
}

const char *groove_factory_name(unsigned index)
{
    return index < GROOVE_FACTORY_PROJECTS ? scenes[index].name : NULL;
}

int groove_factory_build(unsigned index, struct groove_project *p)
{
    if (!p || index >= GROOVE_FACTORY_PROJECTS)
        return GROOVE_PROJECT_INVALID;
    const struct scene *s = &scenes[index];
    memset(p, 0, sizeof *p);
    memset(p->name, ' ', sizeof p->name);
    memcpy(p->name, s->name, strlen(s->name));
    p->tempo = s->bpm;
    p->mute = (uint8_t)(255U << s->count); /* tracks without a part */
    /* Delay time in effect ticks (sample rate / 8), rounded to the nearest
     * stored value: ticks = 166 + 14 * value. */
    unsigned delay = FM1_SAMPLE_RATE * 60U * s->delay_steps / (s->bpm * 32U);
    p->effects[EFFECT_REVERB_DECAY] = s->decay;
    p->effects[EFFECT_DELAY_TIME] = (uint8_t)((delay - 166U + 7U) / 14U);
    p->effects[EFFECT_DELAY_FEEDBACK] = s->feedback;
    p->effects[EFFECT_LEVEL] = s->fx_level;
    groove_sequence_defaults(&p->sequence);
    p->sequence.swing = s->swing;
    /* Wide major and minor voicings for keys: count, then offsets from the root. */
    static const uint8_t open_chords[2][8] = {{4, 4, 11, 14}, {4, 3, 10, 14}};
    memcpy(p->sequence.chord[OPEN_CHORD_ENTRY], open_chords, sizeof open_chords);
    groove_project_arp_defaults(p);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        const struct part empty = {GROOVE_PSG, LEAD, 0, 100, 0};
        const struct part *v = t < s->count ? &s->part[t] : &empty;
        preset(&p->preset[t], v);
        if (t >= s->count)
            continue;
        for (unsigned bar = 0; bar < BARS; ++bar) {
            unsigned root = bar_root(s, bar), minor = bar_minor(s, bar);
            for (unsigned i = 0; i < BAR_STEPS; ++i) {
                struct groove_step *n = &p->step[t][bar * BAR_STEPS + i];
                unsigned bit = 1U << i, chord = 0, gate = 7, tie = 0, pitch = root + 24;
                if (v->role == BEAT || v->role == PERC) {
                    const uint16_t *b = beats[s->rhythm];
                    unsigned sample = v->source == GROOVE_SAMPLE;
                    if (v->role == BEAT && (b[HIT_KICK] & bit))
                        n->drums |= 1U; /* kick: bit 0 of both kits */
                    if (b[HIT_BACKBEAT] & bit)
                        n->drums |=
                            (uint16_t)(1U << (v->role == PERC && sample ? PAD_RIM : PAD_SNARE));
                    if (b[HIT_CLOSED_HAT] & bit)
                        n->drums |= (uint16_t)(1U << (sample ? PAD_CLOSED_HAT : D8_CH));
                    /* An open hat replaces the closed one. */
                    if (b[HIT_OPEN_HAT] & bit) {
                        n->drums &= (uint16_t)~(1U << (sample ? PAD_CLOSED_HAT : D8_CH));
                        n->drums |= (uint16_t)(1U << (sample ? PAD_OPEN_HAT : D8_OH));
                    }
                    if ((b[HIT_PERCUSSION] & bit) && (bar & 1U))
                        n->drums |= (uint16_t)(1U << (sample ? PAD_RIM : D8_RS));
                    /* One fill hit at the very end of the loop. */
                    if (bar == BARS - 1 && i == BAR_STEPS - 1)
                        n->drums |= (uint16_t)(1U << (sample ? PAD_TOM : D8_MT));
                    /* Kick and snare loudest, then hits on the beat. */
                    if (n->drums)
                        n->velocity = (uint8_t)((n->drums & 3U) ? 100
                                                : i % 4 == 0    ? 74
                                                                : 59 + (bar & 1U) * 4);
                    continue;
                }
                if (v->role == BASS) {
                    if (!(bass_masks[s->motif] & bit))
                        continue;
                    /* Root, with a fifth or an octave on a few late steps. */
                    pitch = root + (i == 14 ? 12U : i == 7 || i == 11 ? 7U : 0U);
                    gate = 12;
                } else if (v->role == KEYS || v->role == PAD || v->role == STAB) {
                    /* Steps that strike a chord. */
                    unsigned mask = v->role == STAB ? 0x0444 : v->role == KEYS ? 0x0909 : 0x0001;
                    if (!(mask & bit))
                        continue;
                    pitch = root + 12;
                    chord = minor ? CHORD_MINOR : CHORD_MAJOR;
                    if (v->role == KEYS && v->source == GROOVE_DX7)
                        chord = CHORD_OPEN_MAJOR + minor;
                    if (v->role == PAD) {
                        gate = GATE_FULL;
                        tie = 1;
                    } else if (v->role == KEYS) {
                        gate = 12;
                        tie = i == 0 || i == 8;
                    } else
                        gate = 9;
                } else if (v->role == ARP) {
                    if (i & 1U)
                        continue;
                    /* Eighth notes through the chord; each bar starts one note later. */
                    const unsigned offsets[4] = {0, minor ? 3U : 4U, 7, 12};
                    pitch = root + 24 + offsets[(i / 2 + bar) % 4];
                    gate = 9;
                } else {
                    int degree = melodies[s->motif][i];
                    if (degree < 0)
                        continue;
                    /* Pentatonic, major and minor. */
                    static const uint8_t scale[2][7] = {{0, 2, 4, 7, 9, 12, 14},
                                                        {0, 3, 5, 7, 10, 12, 15}};
                    pitch = root + 24 + scale[minor][degree];
                    gate = 11;
                }
                n->note = (uint8_t)pitch;
                n->velocity = (uint8_t)(i % 4 == 0 ? 100 : i % 2 == 0 ? 88 : 76);
                n->drums = (uint16_t)(chord | (gate << GATE_SHIFT) | (tie << TIE_SHIFT));
            }
        }
    }
    return groove_project_valid(p) ? 0 : GROOVE_PROJECT_INVALID;
}
