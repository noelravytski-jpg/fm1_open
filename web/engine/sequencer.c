/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "internal.h"
#include <string.h>

enum {
    PERIOD = FM1_SAMPLE_RATE * 60U, /* One minute in samples; also the phase span of one step. */
    PAGE_STEPS = 16,
    TICK_MASK = GROOVE_STEPS - 1,
    CHORD_NOTES = 8,
    SEQUENCE_VERSION = 4,
    DEFAULT_NOTE = 60,
    DEFAULT_DRUM_VELOCITY = 100,
    DEFAULT_LOCK_VALUE = 64,
    MIDI_VALUE_MAX = 127,
    SWING_MAX = 50,
    RANDOM_SEED = 0x6d2b79f5
};

/* "None" markers in byte fields. */
enum {
    NO_NOTE = 255,
    LOCK_UNUSED = 255,
    RECORD_STOPPED = 255, /* groove_sequence_record_position results that are not steps */
    RECORD_COUNT_IN = 254
};

/* Fields packed in groove_step.drums of a melodic step; instrument.h has the layout. */
enum {
    CHORD_MASK = 31, /* 0: single note, otherwise chord table index + 1 */
    GATE_SHIFT = 5,
    GATE_MASK = 15,
    PROBABILITY_SHIFT = 9,
    PROBABILITY_MASK = 7,
    TIE_SHIFT = 12,
    ALT_SHIFT = 13, /* GROOVE_STEP_ALT */
    RESERVED_BITS = 0xc000,
    /* A drum step keeps its probability in the high nibble of note. */
    DRUM_PROBABILITY_SHIFT = 4,
    DRUM_RESERVED_MASK = 15
};

/* published.word: bits 0..5 tick, then the flags and fields below. */
enum {
    STATE_PLAYING_SHIFT = 7,
    STATE_PLAYING = 1 << STATE_PLAYING_SHIFT,
    STATE_SEEN = 1 << 8,
    STATE_LOST = 1 << 9,
    STATE_COUNTDOWN_SHIFT = 10,
    STATE_COUNTDOWN_MASK = 31,
    STATE_REWOUND = 1 << 15,
    STATE_TEMPO_SHIFT = 16,
    /* published.positions: bits 0..5 step, bits 6..7 loop length in pages, minus one. */
    POSITION_STEP_MASK = 63,
    POSITION_PAGES_SHIFT = 6,
    POSITION_PAGES_MASK = 3
};

enum { MIDI_START = 0xfa, MIDI_CONTINUE = 0xfb, MIDI_STOP = 0xfc, MIDI_RESET = 0xff };

enum {
    MIDI_CLOCKS_PER_BEAT = 24,
    MIDI_CLOCKS_PER_STEP = 6,
    MIDI_TIMEOUT = FM1_SAMPLE_RATE * 2, /* Clock is lost after two silent seconds. */
    MEASURED_TEMPO_MAX = 999
};

enum {
    TEMPO_DEFAULT = 120,
    TEMPO_MIN = 30,
    TEMPO_MAX = 300,
    TAP_INTERVALS = 4,
    TAP_BOUNCE_MS = 160,
    TAP_TIMEOUT_MS = 2400
};

enum { METRONOME_OFF, METRONOME_RECORDING, METRONOME_ALWAYS };

enum {
    CLICK_SAMPLES = 384,
    CLICK_GAIN = 384,
    CLICK_HALF_PERIOD = 8, /* Samples; also the bit of the click counter that flips. */
    /* One bar of 16 steps; the event that brings the counter to zero already plays. */
    COUNT_IN_EVENTS = 17
};

/* The setting argument of groove_step_setting and groove_step_setting_edit. */
enum {
    STEP_VELOCITY,
    STEP_GATE,
    STEP_PROBABILITY,
    STEP_CHORD,
    STEP_TIE,
    STEP_LOCK, /* 0: none, otherwise parameter + 1 */
    STEP_LOCK_VALUE
};

/* The setting argument of groove_sequence_setting and groove_sequence_setting_edit. */
enum { RHYTHM_SWING, RHYTHM_CLICK, RHYTHM_COUNT_IN };

/* Undo tags: quick repeats of the same tag share one undo step. */
enum {
    UNDO_STEP = 0x10000,
    UNDO_LENGTH = 0x20000,
    UNDO_TEMPO = 0x30000,
    UNDO_STEP_SETTING = 0x40000,
    UNDO_SEQUENCE_SETTING = 0x50000,
    UNDO_CHORD = 0x60000
};

static struct groove_step pattern[GROOVE_TRACKS][GROOVE_STEPS];
static uint8_t lengths[GROOVE_TRACKS];
static uint64_t active[GROOVE_TRACKS], drum_active[GROOVE_TRACKS][GROOVE_PADS];
static unsigned tempo = TEMPO_DEFAULT, clock_mode;

static struct {
    uint32_t last;
    uint16_t interval[TAP_INTERVALS];
    uint8_t armed, count, next;
} tap_tempo; /* Control-owned; never consulted by the audio owners. */
static struct groove_sequence_options options;

static struct clock_state {
    uint32_t phase, age, intervals, random;
    uint32_t gate[GROOVE_TRACKS];
    uint16_t measured_tempo, click;
    uint8_t playing, first, seen, lost, measured, tick, pulse, countdown;
    uint8_t next[GROOVE_TRACKS], current[GROOVE_TRACKS], length[GROOVE_TRACKS];
    uint8_t tied[GROOVE_TRACKS], held[GROOVE_TRACKS][CHORD_NOTES];
} sequence_clock, saved_clock;

static struct {
    uint32_t word;
    uint8_t positions[GROOVE_TRACKS];
} published;

/* Note count, then semitones above the root; same order as the names below. */
static const uint8_t common_chords[][CHORD_NOTES] = {
    {3, 4, 7}, {3, 3, 7}, {4, 4, 7, 11}, {4, 3, 7, 10}, {4, 4, 7, 10}, {3, 2, 7},
    {3, 5, 7}, {3, 3, 6}, {3, 4, 8},     {2, 7},        {2, 12},       {4, 4, 7, 14}};

__attribute__((cold, minsize)) const char *groove_sequence_chord_name(unsigned id)
{
    static const char *const names[] = {"MAJOR", "MINOR", "MAJ7", "MIN7",  "DOM7",   "SUS2",
                                        "SUS4",  "DIM",   "AUG",  "FIFTH", "OCTAVE", "ADD9"};
    if (!id || id > GROOVE_CHORDS || !options.chord[id - 1][0])
        return "SINGLE";
    for (unsigned i = 0; i < sizeof common_chords / sizeof common_chords[0]; ++i)
        if (!memcmp(options.chord[id - 1], common_chords[i], CHORD_NOTES))
            return names[i];
    return "CUSTOM";
}

void groove_sequence_defaults(struct groove_sequence_options *o)
{
    memset(o, 0, sizeof *o);
    o->version = SEQUENCE_VERSION;
    memcpy(o->chord, common_chords, sizeof common_chords);
    memset(o->lock, LOCK_UNUSED, sizeof o->lock);
}

__attribute__((cold, minsize)) int groove_sequence_valid(const struct groove_project *p)
{
    const struct groove_sequence_options *o = &p->sequence;
    if (o->version != SEQUENCE_VERSION || o->swing > SWING_MAX || o->metronome > METRONOME_ALWAYS ||
        o->count_in > 1)
        return 0;
    /* Chords: empty or 2..8 notes, offsets ascending, unused entries zero. */
    for (unsigned c = 0; c < GROOVE_CHORDS; ++c) {
        const uint8_t *chord = o->chord[c];
        unsigned count = chord[0];
        if (count == 1 || count > CHORD_NOTES)
            return 0;
        for (unsigned i = 1; i < CHORD_NOTES; ++i) {
            if (i < count &&
                (!chord[i] || chord[i] > MIDI_VALUE_MAX || (i > 1 && chord[i] <= chord[i - 1])))
                return 0;
            if (i >= count && chord[i])
                return 0;
        }
    }
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        for (unsigned s = 0; s < GROOVE_STEPS; ++s) {
            const struct groove_step *cell = &p->step[t][s];
            if (cell->note > MIDI_VALUE_MAX || cell->velocity > MIDI_VALUE_MAX)
                return 0;
            if (p->preset[t].type == GROOVE_808 || p->preset[t].type == GROOVE_SAMPLE) {
                if (cell->note & DRUM_RESERVED_MASK)
                    return 0;
                /* Sampler patterns address only the eight active pads. */
                if (p->preset[t].type == GROOVE_SAMPLE && (cell->drums >> SAMPLE_DRUM_PADS))
                    return 0;
            } else {
                unsigned id = cell->drums & CHORD_MASK;
                if ((cell->drums & RESERVED_BITS) || id > GROOVE_CHORDS ||
                    (id && !o->chord[id - 1][0]))
                    return 0;
                /* The highest chord note must stay in the MIDI range. */
                if (id && cell->note + o->chord[id - 1][o->chord[id - 1][0] - 1] > MIDI_VALUE_MAX)
                    return 0;
            }
        }
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i) {
        const struct groove_parameter_lock *lock = &o->lock[i];
        if (lock->track == LOCK_UNUSED)
            continue;
        if (lock->track >= GROOVE_TRACKS || lock->step >= GROOVE_STEPS ||
            lock->value > MIDI_VALUE_MAX)
            return 0;
        /* Same limits as groove_lock_parameter_count, for the type stored in the project. */
        unsigned type = p->preset[lock->track].type,
                 limit = type == GROOVE_DX7      ? 145
                         : type == GROOVE_303    ? BASS303_NPARAMS
                         : type == GROOVE_SAMPLE ? SAMPLE_DRUM_PADS * SAMPLE_DRUM_PARAMS
                         : type == GROOVE_808    ? 1
                                                 : 4;
        if (lock->parameter >= limit)
            return 0;
        /* At most one lock per step. */
        for (unsigned j = 0; j < i; ++j)
            if (o->lock[j].track == lock->track && o->lock[j].step == lock->step)
                return 0;
    }
    return 1;
}

/* Rebuild the 64-bit "step is used" masks that the panel draws from. */
static __attribute__((noinline, minsize)) void masks(unsigned track)
{
    active[track] = 0;
    memset(drum_active[track], 0, sizeof drum_active[track]);
    unsigned pads = groove_pad_count(track);
    uint64_t bit = 1;
    for (unsigned s = 0; s < GROOVE_STEPS; ++s, bit <<= 1) {
        if (pads ? pattern[track][s].drums != 0 : pattern[track][s].velocity != 0)
            active[track] |= bit;
        if (pads)
            for (unsigned d = 0; d < pads; ++d)
                if (pattern[track][s].drums & (1U << d))
                    drum_active[track][d] |= bit;
    }
}

static FM1_DSP_CODE void release_track(struct clock_state *c, unsigned track)
{
    for (unsigned d = 0; d < groove_pad_count(track); ++d)
        groove_note(track, groove_pad_note(track, d), 0, 1);
    for (unsigned n = 0; n < CHORD_NOTES; ++n)
        if (c->held[track][n] != NO_NOTE) {
            groove_note(track, c->held[track][n], 0, 1);
            c->held[track][n] = NO_NOTE;
        }
    c->gate[track] = 0;
    c->tied[track] = 0;
}

static FM1_DSP_CODE void release(struct clock_state *c)
{
    for (unsigned i = 0; i < GROOVE_TRACKS; ++i) {
        release_track(c, i);
        groove_lock_restore(i);
    }
}

/* Copy the clock into plain words that the control task reads without a gate. */
static FM1_DSP_CODE void clock_publish(void)
{
    const struct clock_state *c = &sequence_clock;
    for (unsigned i = 0; i < GROOVE_TRACKS; ++i)
        published.positions[i] =
            (uint8_t)(c->current[i] | ((c->length[i] / PAGE_STEPS - 1U) << POSITION_PAGES_SHIFT));
    published.word = c->tick | (c->playing ? STATE_PLAYING : 0U) | (c->seen ? STATE_SEEN : 0U) |
                     (c->lost ? STATE_LOST : 0U) |
                     ((uint32_t)c->countdown << STATE_COUNTDOWN_SHIFT) |
                     (c->first && !c->tick ? STATE_REWOUND : 0U) |
                     ((uint32_t)c->measured_tempo << STATE_TEMPO_SHIFT);
}

/* Internal clock: swing makes even steps longer and odd steps shorter. */
static FM1_DSP_CODE unsigned step_period(const struct clock_state *c)
{
    return PERIOD / 100U *
           (unsigned)(100 + (c->tick & 1U ? -(int)options.swing : (int)options.swing));
}

/* MIDI clock: the same swing in whole clocks, rounded, at most 3 of 6. */
static FM1_DSP_CODE unsigned step_pulses(const struct clock_state *c)
{
    unsigned shift = (options.swing * 3U + SWING_MAX / 2) / SWING_MAX;
    return c->tick & 1U ? MIDI_CLOCKS_PER_STEP - shift : MIDI_CLOCKS_PER_STEP + shift;
}

/* Note length in sixteenths of a step: 0 means half, 15 means the full step. */
static FM1_DSP_CODE unsigned gate_value(const struct groove_step *cell)
{
    unsigned gate = (cell->drums >> GATE_SHIFT) & GATE_MASK;
    return gate ? gate == GATE_MASK ? 16 : gate : 8;
}

static FM1_DSP_CODE void sequence_event(void)
{
    struct clock_state *c = &sequence_clock;
    /* Click on every quarter note: always while counting in, else as the metronome is set. */
    if (!(c->tick & 3U) && (c->countdown || options.metronome == METRONOME_ALWAYS ||
                            (options.metronome == METRONOME_RECORDING && groove_edit_recording())))
        c->click = CLICK_SAMPLES;
    /* Counting in: no notes until the counter runs out. */
    if (c->countdown && --c->countdown) {
        clock_publish();
        return;
    }
    for (unsigned track = 0; track < GROOVE_TRACKS; ++track) {
        unsigned step = c->next[track];
        /* A requested loop length takes effect only at the loop start. */
        if (!step)
            c->length[track] = lengths[track];
        c->current[track] = (uint8_t)step;
        c->next[track] = (uint8_t)((step + 1U) % c->length[track]);
        if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
            continue;
        const struct groove_step *cell = &pattern[track][step];
        unsigned pads = groove_pad_count(track);
        unsigned probability = pads ? cell->note >> DRUM_PROBABILITY_SHIFT
                                    : (cell->drums >> PROBABILITY_SHIFT) & PROBABILITY_MASK;
        /* 32-bit xorshift random generator, advanced once per track and step. */
        c->random ^= c->random << 13;
        c->random ^= c->random >> 17;
        c->random ^= c->random << 5;
        groove_lock_restore(track);
        for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
            if (options.lock[i].track == track && options.lock[i].step == step)
                groove_lock_apply(track, options.lock[i].parameter, options.lock[i].value);
        /* Probability 0 always plays, 1..7 play that many times out of eight. */
        if (probability && (c->random & 7U) >= probability) {
            release_track(c, track);
            continue;
        }
        if (pads) {
            release_track(c, track);
            for (unsigned d = 0; d < pads; ++d)
                if (cell->drums & (1U << d))
                    groove_note(track, groove_pad_note(track, d),
                                cell->velocity ? cell->velocity : DEFAULT_DRUM_VELOCITY, 1);
            /* Drums always use a half-step gate. */
            c->gate[track] =
                clock_mode == GROOVE_CLOCK_MIDI ? (step_pulses(c) + 1U) / 2U : step_period(c) / 2U;
            continue;
        }
        unsigned chord = cell->drums & CHORD_MASK, count = chord ? options.chord[chord - 1][0] : 1;
        /* An empty step ends the previous note unless that note is tied over. */
        if (!cell->velocity) {
            if (!c->tied[track])
                release_track(c, track);
            continue;
        }
        uint8_t notes[CHORD_NOTES];
        memset(notes, NO_NOTE, sizeof notes);
        for (unsigned n = 0; n < count; ++n) {
            unsigned note = cell->note + (n && chord ? options.chord[chord - 1][n] : 0);
            if (note <= MIDI_VALUE_MAX)
                notes[n] = (uint8_t)note;
        }
        /* Release old notes; after a tie, keep those the new step also plays. */
        for (unsigned n = 0; n < CHORD_NOTES; ++n)
            if (c->held[track][n] != NO_NOTE) {
                unsigned keep = 0;
                if (c->tied[track])
                    for (unsigned k = 0; k < CHORD_NOTES; ++k)
                        keep |= notes[k] == c->held[track][n];
                if (!keep) {
                    groove_note(track, c->held[track][n], 0, 1);
                    c->held[track][n] = NO_NOTE;
                }
            }
        /* Start only the notes that are not already sounding. */
        for (unsigned n = 0; n < count; ++n)
            if (notes[n] != NO_NOTE) {
                unsigned held = 0;
                for (unsigned k = 0; k < CHORD_NOTES; ++k)
                    held |= c->held[track][k] == notes[n];
                if (!held)
                    groove_note_ex(track, notes[n], cell->velocity, 1,
                                   (cell->drums >> ALT_SHIFT) & 1U);
            }
        memcpy(c->held[track], notes, sizeof notes);
        c->tied[track] = (cell->drums >> TIE_SHIFT) & 1U;
        /* Gate time in MIDI clocks (rounded up) or in phase units. */
        c->gate[track] = clock_mode == GROOVE_CLOCK_MIDI
                             ? (step_pulses(c) * gate_value(cell) + 15U) / 16U
                             : step_period(c) / 16U * gate_value(cell);
    }
    clock_publish();
}

__attribute__((cold, minsize)) void groove_sequence_init(void)
{
    memset(pattern, 0, sizeof pattern);
    memset(active, 0, sizeof active);
    memset(drum_active, 0, sizeof drum_active);
    memset(&sequence_clock, 0, sizeof sequence_clock);
    memset(lengths, GROOVE_STEPS, sizeof lengths);
    tempo = TEMPO_DEFAULT;
    memset(&tap_tempo, 0, sizeof tap_tempo);
    groove_sequence_defaults(&options);
    sequence_clock.first = 1;
    sequence_clock.random = RANDOM_SEED;
    memset(sequence_clock.held, NO_NOTE, sizeof sequence_clock.held);
    memset(sequence_clock.length, GROOVE_STEPS, sizeof sequence_clock.length);
    clock_publish();
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        for (unsigned s = 0; s < GROOVE_STEPS; ++s)
            pattern[t][s].note = groove_pad_count(t) ? 0 : DEFAULT_NOTE;
}

FM1_DSP_CODE unsigned groove_clock_mode(void)
{
    return clock_mode;
}

__attribute__((cold, minsize)) void groove_clock_set(unsigned mode)
{
    if (mode > GROOVE_CLOCK_MIDI || mode == clock_mode)
        return;
    fm1_web_pause();
    groove_midi_transport(0, MIDI_STOP);
    groove_midi_clock_reset();
    release(&sequence_clock);
    groove_arp_reset(1);
    memset(&sequence_clock, 0, sizeof sequence_clock);
    sequence_clock.first = 1;
    sequence_clock.random = RANDOM_SEED;
    memset(sequence_clock.held, NO_NOTE, sizeof sequence_clock.held);
    for (unsigned i = 0; i < GROOVE_TRACKS; ++i)
        sequence_clock.length[i] = lengths[i];
    clock_publish();
    clock_mode = mode;
    tap_tempo.armed = 0;
    fm1_web_resume();
}

/* MIDI Song Position Pointer: the position counts sixteenth notes. */
FM1_DSP_CODE void groove_sequence_position(unsigned position)
{
    if (clock_mode != GROOVE_CLOCK_MIDI)
        return;
    struct clock_state *c = &sequence_clock;
    release(c);
    groove_arp_reset(0);
    c->tick = (uint8_t)(position & TICK_MASK);
    c->phase = c->pulse = 0;
    c->countdown = 0;
    c->first = 1;
    for (unsigned i = 0; i < GROOVE_TRACKS; ++i) {
        c->length[i] = lengths[i];
        c->next[i] = c->current[i] = (uint8_t)(position % c->length[i]);
    }
    clock_publish();
}

FM1_DSP_CODE void groove_sequence_transport(uint8_t status)
{
    groove_midi_transport(0, status);
    struct clock_state *c = &sequence_clock;
    if (status == MIDI_START || status == MIDI_RESET) {
        release(c);
        groove_arp_reset(status == MIDI_RESET);
        c->phase = c->tick = c->pulse = 0;
        c->first = 1;
        c->playing = status == MIDI_START;
        c->countdown = status == MIDI_START && options.count_in && groove_edit_recording()
                           ? COUNT_IN_EVENTS
                           : 0;
        for (unsigned i = 0; i < GROOVE_TRACKS; ++i) {
            c->next[i] = c->current[i] = 0;
            c->length[i] = lengths[i];
        }
    } else if (status == MIDI_CONTINUE)
        c->playing = 1;
    else if (status == MIDI_STOP) {
        c->playing = 0;
        c->countdown = c->click = 0;
        release(c);
        groove_arp_reset(1);
    }
    /* While stopped, requested loop lengths apply at once. */
    if (!c->playing)
        for (unsigned i = 0; i < GROOVE_TRACKS; ++i) {
            c->length[i] = lengths[i];
            c->next[i] %= c->length[i];
            c->current[i] %= c->length[i];
        }
    if (status == MIDI_START || status == MIDI_CONTINUE || status == MIDI_RESET) {
        c->lost = 0;
        c->age = 0;
    }
    clock_publish();
}

/* One received MIDI clock: measure the tempo, then advance playback. */
FM1_DSP_CODE void groove_sequence_clock(void)
{
    if (clock_mode != GROOVE_CLOCK_MIDI)
        return;
    struct clock_state *c = &sequence_clock;
    if (c->seen && c->age < MIDI_TIMEOUT) {
        c->intervals += c->age;
        /* One beat is complete: its length in samples gives the BPM, rounded. */
        if (++c->measured == MIDI_CLOCKS_PER_BEAT) {
            unsigned bpm = c->intervals ? (PERIOD + c->intervals / 2U) / c->intervals : 0;
            c->measured_tempo = (uint16_t)(bpm > MEASURED_TEMPO_MAX ? MEASURED_TEMPO_MAX : bpm);
            c->intervals = c->measured = 0;
        }
    } else {
        c->intervals = c->measured = c->measured_tempo = 0;
    }
    c->seen = 1;
    c->age = 0;
    if (c->playing) {
        groove_arp_clock();
        if (c->first) {
            c->first = 0;
            sequence_event();
        } else {
            for (unsigned i = 0; i < GROOVE_TRACKS; ++i)
                if (c->gate[i] && !c->tied[i] && !--c->gate[i])
                    release_track(c, i);
            if (++c->pulse >= step_pulses(c)) {
                c->pulse = 0;
                c->tick = (uint8_t)((c->tick + 1U) & TICK_MASK);
                sequence_event();
            }
        }
    }
    clock_publish();
}

FM1_DSP_CODE void groove_sequence_render(void)
{
    groove_midi_clock(0, tempo);
    struct clock_state *c = &sequence_clock;
    if (clock_mode == GROOVE_CLOCK_MIDI) {
        /* Here only the timeout runs; steps advance in groove_sequence_clock. */
        if (c->age < MIDI_TIMEOUT)
            c->age += FM1_BLOCK_FRAMES;
        if (c->age >= MIDI_TIMEOUT && (c->playing || c->seen)) {
            c->seen = 0;
            c->lost = 1;
            c->measured_tempo = 0;
            groove_sequence_transport(MIDI_STOP);
        }
        return;
    }
    groove_arp_render(tempo);
    if (!c->playing)
        return;
    if (c->first || c->phase >= step_period(c)) {
        if (c->first)
            c->first = 0;
        else {
            c->phase -= step_period(c);
            c->tick = (uint8_t)((c->tick + 1U) & TICK_MASK);
        }
        sequence_event();
    }
    for (unsigned i = 0; i < GROOVE_TRACKS; ++i)
        if (c->gate[i] && !c->tied[i] && c->phase >= c->gate[i])
            release_track(c, i);
    c->phase += tempo * 4U * FM1_BLOCK_FRAMES; /* Four steps per beat. */
}

/* Metronome: a square wave that fades out with the click counter. */
FM1_DSP_CODE void groove_sequence_click(int32_t *out, unsigned frames)
{
    struct clock_state *c = &sequence_clock;
    for (unsigned i = 0; i < frames && c->click; ++i, --c->click) {
        int32_t click = (c->click & CLICK_HALF_PERIOD ? 1 : -1) * (int32_t)c->click * CLICK_GAIN;
        for (unsigned ch = 0; ch < 2; ++ch) {
            int64_t sum = (int64_t)out[i * 2 + ch] + click;
            out[i * 2 + ch] = sum > INT32_MAX   ? INT32_MAX
                              : sum < INT32_MIN ? INT32_MIN
                                                : (int32_t)sum;
        }
    }
}

unsigned groove_sequence_count_in(void)
{
    return (published.word >> STATE_COUNTDOWN_SHIFT) & STATE_COUNTDOWN_MASK;
}

unsigned groove_sequence_rewound(void)
{
    return (published.word & STATE_REWOUND) != 0;
}

FM1_DSP_CODE unsigned groove_sequence_record_position(unsigned track)
{
    const struct clock_state *c = &sequence_clock;
    if (!c->playing)
        return RECORD_STOPPED;
    if (c->countdown)
        return RECORD_COUNT_IN;
    if (c->first)
        return c->next[track];
    /* From the middle of a step on, a live note belongs to the next step. */
    unsigned late = clock_mode == GROOVE_CLOCK_MIDI ? c->pulse * 2U >= step_pulses(c)
                                                    : c->phase >= step_period(c) / 2U;
    return late ? c->next[track] : c->current[track];
}

/* Save the clock before a project load and put it back after, so playback goes on. */
__attribute__((cold, minsize)) void groove_sequence_keep_transport(unsigned restore)
{
    fm1_web_pause();
    if (!restore)
        saved_clock = sequence_clock;
    else {
        sequence_clock = saved_clock;
        memset(sequence_clock.held, NO_NOTE, sizeof sequence_clock.held);
        memset(sequence_clock.gate, 0, sizeof sequence_clock.gate);
        memset(sequence_clock.tied, 0, sizeof sequence_clock.tied);
        for (unsigned i = 0; i < GROOVE_TRACKS; ++i) {
            sequence_clock.length[i] = lengths[i];
            sequence_clock.next[i] %= sequence_clock.length[i];
            sequence_clock.current[i] %= sequence_clock.length[i];
        }
        clock_publish();
    }
    fm1_web_resume();
}

__attribute__((cold, minsize)) void groove_sequence_edit(unsigned track, unsigned step,
                                                         unsigned note, unsigned velocity)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return;
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS || note > MIDI_VALUE_MAX ||
        velocity > MIDI_VALUE_MAX)
        return;
    struct groove_step *cell = &pattern[track][step];
    /* pad is -1 on a melodic track; a drum note without a pad is ignored. */
    int pad = groove_pad_count(track) ? groove_pad_index(track, note) : -1;
    if (groove_pad_count(track) && pad < 0)
        return;
    /* With a new root, the highest note of the step's chord must stay in the MIDI range. */
    unsigned chord = cell->drums & CHORD_MASK;
    if (pad < 0 && chord &&
        note + options.chord[chord - 1][options.chord[chord - 1][0] - 1] > MIDI_VALUE_MAX)
        return;
    uint16_t drums = pad < 0    ? cell->drums
                     : velocity ? cell->drums | (uint16_t)(1U << pad)
                                : cell->drums & (uint16_t)~(1U << pad);
    unsigned unchanged = pad < 0
                             ? (cell->note == note && cell->velocity == velocity)
                             : (cell->drums == drums && (!velocity || cell->velocity == velocity));
    if (unchanged)
        return;
    groove_edit_checkpoint(UNDO_STEP + track * GROOVE_STEPS + step);
    fm1_web_pause();
    if (pad >= 0) {
        cell->drums = drums;
        if (velocity)
            cell->velocity = (uint8_t)velocity;
    } else {
        cell->note = (uint8_t)note;
        cell->velocity = (uint8_t)velocity;
    }
    fm1_web_resume();
    masks(track);
    groove_project_touch();
}

unsigned groove_sequence_length(unsigned track)
{
    return track < GROOVE_TRACKS ? lengths[track] : 0;
}

__attribute__((cold, minsize)) void groove_sequence_length_set(unsigned track, unsigned steps)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return;
    if (track >= GROOVE_TRACKS || !steps || steps > GROOVE_STEPS || (steps & (PAGE_STEPS - 1)) ||
        lengths[track] == steps)
        return;
    groove_edit_checkpoint(UNDO_LENGTH + track);
    fm1_web_pause();
    lengths[track] = (uint8_t)steps;
    struct clock_state *c = &sequence_clock;
    /* During playback the next loop start picks up the new length. */
    if (!c->playing) {
        c->length[track] = (uint8_t)steps;
        c->next[track] %= steps;
        c->current[track] %= steps;
        clock_publish();
    }
    fm1_web_resume();
    groove_project_touch();
}

__attribute__((cold, minsize)) void groove_tempo_edit(int delta)
{
    if (clock_mode == GROOVE_CLOCK_MIDI)
        return;
    /* Clamp without overflow for any delta. */
    int next = delta < TEMPO_MIN - (int)tempo   ? TEMPO_MIN
               : delta > TEMPO_MAX - (int)tempo ? TEMPO_MAX
                                                : (int)tempo + delta;
    if ((unsigned)next == tempo)
        return;
    groove_edit_checkpoint(UNDO_TEMPO);
    fm1_web_pause();
    tempo = (unsigned)next;
    fm1_web_resume();
    groove_project_touch();
}

unsigned groove_tempo_saved(void)
{
    return tempo;
}

unsigned groove_tempo_current(void)
{
    return clock_mode == GROOVE_CLOCK_MIDI ? (unsigned)(published.word >> STATE_TEMPO_SHIFT)
                                           : tempo;
}

__attribute__((cold, minsize)) int groove_tempo_tap(uint32_t now)
{
    if (clock_mode == GROOVE_CLOCK_MIDI) {
        tap_tempo.armed = 0;
        return -1;
    }
    /* The first tap, or one after a long pause, only starts the measurement. */
    unsigned dt = now - tap_tempo.last;
    if (!tap_tempo.armed || dt > TAP_TIMEOUT_MS) {
        tap_tempo.last = now;
        tap_tempo.armed = 1;
        tap_tempo.count = tap_tempo.next = 0;
        return 0;
    }
    if (dt < TAP_BOUNCE_MS)
        return 0; /* Bounce cannot move the accepted timestamp. */
    tap_tempo.last = now;
    /* A deliberate tempo change starts a new average, rather than dragging
     * several old beats into it. Normal human timing uses up to four beats. */
    if (tap_tempo.count) {
        unsigned previous =
            tap_tempo.interval[(tap_tempo.next + TAP_INTERVALS - 1U) & (TAP_INTERVALS - 1U)];
        /* Shorter than 3/4 or longer than 4/3 of the previous interval. */
        if (dt * 4U < previous * 3U || dt * 3U > previous * 4U)
            tap_tempo.count = tap_tempo.next = 0;
    }
    tap_tempo.interval[tap_tempo.next] = (uint16_t)dt;
    tap_tempo.next = (tap_tempo.next + 1U) & (TAP_INTERVALS - 1U);
    if (tap_tempo.count < TAP_INTERVALS)
        ++tap_tempo.count;
    unsigned sum = 0;
    for (unsigned i = 0; i < tap_tempo.count; ++i)
        sum += tap_tempo.interval[i];
    /* Allow human timing variation around 30/300 BPM. The editor clamps
     * the result; a slightly fast tap must not be mistaken for bounce. */
    unsigned bpm = (60000U * tap_tempo.count + sum / 2U) / sum;
    groove_tempo_edit((int)bpm - (int)tempo);
    return (int)tempo;
}

void groove_sequence_view(unsigned track, unsigned step, struct groove_view *v)
{
    uint32_t state = published.word, position = published.positions[track];
    v->clock_mode = (uint8_t)clock_mode;
    v->clock_state = (state & STATE_LOST)   ? GROOVE_CLOCK_LOST
                     : (state & STATE_SEEN) ? GROOVE_CLOCK_LOCKED
                                            : GROOVE_CLOCK_WAIT;
    v->tempo =
        clock_mode == GROOVE_CLOCK_MIDI ? (uint16_t)(state >> STATE_TEMPO_SHIFT) : (uint16_t)tempo;
    v->playing = (state >> STATE_PLAYING_SHIFT) & 1U;
    unsigned pages = ((position >> POSITION_PAGES_SHIFT) & POSITION_PAGES_MASK) + 1U;
    v->sequence_length = (uint8_t)(pages * PAGE_STEPS);
    v->next_length = lengths[track];
    v->play_step = position & POSITION_STEP_MASK;
    v->step = pattern[track][step];
    v->active_steps = active[track];
}

uint64_t groove_drum_steps(unsigned track, unsigned drum)
{
    return track < GROOVE_TRACKS && drum < GROOVE_PADS ? drum_active[track][drum] : 0;
}

__attribute__((cold, minsize)) void groove_sequence_source_changed(unsigned track)
{
    memset(sequence_clock.held[track], NO_NOTE, CHORD_NOTES);
    sequence_clock.gate[track] = sequence_clock.tied[track] = 0;
    masks(track);
}

__attribute__((cold, minsize)) void groove_sequence_copy(struct groove_project *p)
{
    memcpy(p->step, pattern, sizeof pattern);
    p->sequence = options;
    p->tempo = (uint16_t)tempo;
    /* Loop length in pages; 64 steps wrap to 0. */
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        p->preset[t].sequence_pages = (uint8_t)((lengths[t] >> 4) & 3U);
}

__attribute__((cold, minsize)) void groove_sequence_restore(const struct groove_project *p)
{
    /* With a live Play track the clock keeps running; only held notes are forgotten. */
    unsigned session = 0;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        session |= groove_track_role(t) == GROOVE_TRACK_PLAY;
    struct clock_state saved = sequence_clock;
    groove_sequence_init();
    if (session) {
        sequence_clock = saved;
        for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
            struct clock_state *c = &sequence_clock;
            memset(c->held[t], NO_NOTE, sizeof c->held[t]);
            c->gate[t] = c->tied[t] = 0;
        }
    }
    memcpy(pattern, p->step, sizeof pattern);
    options = p->sequence;
    tempo = p->tempo;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        lengths[t] =
            p->preset[t].sequence_pages ? p->preset[t].sequence_pages * PAGE_STEPS : GROOVE_STEPS;
        sequence_clock.length[t] = lengths[t];
        sequence_clock.next[t] %= lengths[t];
        sequence_clock.current[t] %= lengths[t];
        groove_sequence_source_changed(t);
    }
    clock_publish();
}

void groove_sequence_read(unsigned track, unsigned first, struct groove_step *cells, unsigned count)
{
    if (track < GROOVE_TRACKS && first <= GROOVE_STEPS && count <= GROOVE_STEPS - first)
        memcpy(cells, pattern[track] + first, count * sizeof *cells);
}

__attribute__((cold, minsize)) void groove_sequence_replace(unsigned track, unsigned first,
                                                            const struct groove_step *cells,
                                                            unsigned count)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return;
    if (track >= GROOVE_TRACKS || first > GROOVE_STEPS || count > GROOVE_STEPS - first)
        return;
    fm1_web_pause();
    memcpy(pattern[track] + first, cells, count * sizeof *cells);
    fm1_web_resume();
    masks(track);
    groove_project_touch();
}

void groove_sequence_options_copy(struct groove_sequence_options *o)
{
    *o = options;
}

void groove_sequence_options_set(const struct groove_sequence_options *o)
{
    fm1_web_pause();
    options = *o;
    fm1_web_resume();
    groove_project_touch();
}

/* value + delta, clamped to 0..max. */
static unsigned adjusted(unsigned value, int delta, unsigned max)
{
    if (delta < -(int)value)
        return 0;
    if (delta > (int)max - (int)value)
        return max;
    return (unsigned)((int)value + delta);
}

unsigned groove_step_setting(unsigned track, unsigned step, unsigned setting)
{
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS)
        return 0;
    const struct groove_step *cell = &pattern[track][step];
    unsigned pads = groove_pad_count(track);
    if (setting == STEP_VELOCITY)
        return cell->velocity;
    if (setting == STEP_GATE)
        return pads ? GATE_MASK : (cell->drums >> GATE_SHIFT) & GATE_MASK;
    if (setting == STEP_PROBABILITY)
        return pads ? cell->note >> DRUM_PROBABILITY_SHIFT
                    : (cell->drums >> PROBABILITY_SHIFT) & PROBABILITY_MASK;
    if (setting == STEP_CHORD)
        return pads ? 0 : cell->drums & CHORD_MASK;
    if (setting == STEP_TIE)
        return pads ? 0 : (cell->drums >> TIE_SHIFT) & 1U;
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
        if (options.lock[i].track == track && options.lock[i].step == step)
            return setting == STEP_LOCK ? options.lock[i].parameter + 1U : options.lock[i].value;
    return 0;
}

__attribute__((cold, minsize)) int groove_step_setting_edit(unsigned track, unsigned step,
                                                            unsigned setting, int delta)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return -1;
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS || setting > STEP_LOCK_VALUE || !delta)
        return -1;
    unsigned pads = groove_pad_count(track), old = groove_step_setting(track, step, setting);
    if (pads && (setting == STEP_GATE || setting == STEP_CHORD || setting == STEP_TIE))
        return -1;
    unsigned max = setting == STEP_VELOCITY || setting == STEP_LOCK_VALUE ? MIDI_VALUE_MAX
                   : setting == STEP_GATE                                 ? GATE_MASK
                   : setting == STEP_PROBABILITY                          ? PROBABILITY_MASK
                   : setting == STEP_CHORD                                ? GROOVE_CHORDS
                   : setting == STEP_TIE                                  ? 1
                                         : groove_lock_parameter_count(track),
             next = adjusted(old, delta, max);
    if (next == old)
        return 0;
    /* The chord must exist and its highest note must stay in the MIDI range. */
    if (setting == STEP_CHORD && next &&
        (!options.chord[next - 1][0] ||
         pattern[track][step].note + options.chord[next - 1][options.chord[next - 1][0] - 1] >
             MIDI_VALUE_MAX))
        return -1;
    /* Use this step's lock; choosing a parameter may claim a free one. */
    unsigned lock = GROOVE_LOCKS;
    if (setting >= STEP_LOCK) {
        for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
            if (options.lock[i].track == track && options.lock[i].step == step) {
                lock = i;
                break;
            }
        if (lock == GROOVE_LOCKS && setting == STEP_LOCK && next)
            for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
                if (options.lock[i].track == LOCK_UNUSED) {
                    lock = i;
                    break;
                }
        if (lock == GROOVE_LOCKS)
            return -1;
    }
    groove_edit_checkpoint(UNDO_STEP_SETTING + track * 512U + step * 8U + setting);
    fm1_web_pause();
    struct groove_step *cell = &pattern[track][step];
    if (setting == STEP_VELOCITY)
        cell->velocity = (uint8_t)next;
    else if (setting == STEP_GATE)
        cell->drums = (uint16_t)((cell->drums & ~(GATE_MASK << GATE_SHIFT)) | (next << GATE_SHIFT));
    else if (setting == STEP_PROBABILITY) {
        if (pads)
            cell->note = (uint8_t)(next << DRUM_PROBABILITY_SHIFT);
        else
            cell->drums = (uint16_t)((cell->drums & ~(PROBABILITY_MASK << PROBABILITY_SHIFT)) |
                                     (next << PROBABILITY_SHIFT));
    } else if (setting == STEP_CHORD)
        cell->drums = (uint16_t)((cell->drums & ~CHORD_MASK) | next);
    else if (setting == STEP_TIE)
        cell->drums = (uint16_t)((cell->drums & ~(1 << TIE_SHIFT)) | (next << TIE_SHIFT));
    else if (setting == STEP_LOCK) {
        options.lock[lock].track = next ? (uint8_t)track : LOCK_UNUSED;
        options.lock[lock].step = (uint8_t)step;
        options.lock[lock].parameter = (uint8_t)(next ? next - 1 : 0);
        options.lock[lock].value = DEFAULT_LOCK_VALUE;
    } else
        options.lock[lock].value = (uint8_t)next;
    fm1_web_resume();
    masks(track);
    groove_project_touch();
    return 0;
}

unsigned groove_sequence_setting(unsigned setting)
{
    return setting == RHYTHM_SWING      ? options.swing
           : setting == RHYTHM_CLICK    ? options.metronome
           : setting == RHYTHM_COUNT_IN ? options.count_in
                                        : 0;
}

__attribute__((cold, minsize)) void groove_sequence_setting_edit(unsigned setting, int delta)
{
    if (setting > RHYTHM_COUNT_IN || !delta)
        return;
    unsigned old = groove_sequence_setting(setting);
    unsigned max = setting == RHYTHM_SWING   ? SWING_MAX
                   : setting == RHYTHM_CLICK ? METRONOME_ALWAYS
                                             : 1;
    unsigned next = adjusted(old, delta, max);
    if (next == old)
        return;
    groove_edit_checkpoint(UNDO_SEQUENCE_SETTING + setting);
    fm1_web_pause();
    if (!setting) /* RHYTHM_SWING */
        options.swing = (uint8_t)next;
    else if (setting == RHYTHM_CLICK)
        options.metronome = (uint8_t)next;
    else
        options.count_in = (uint8_t)next;
    fm1_web_resume();
    groove_project_touch();
}

/* Live recording: the step's alt flag follows alt hold at note-on. */
__attribute__((cold, minsize)) void groove_sequence_alt(unsigned track, unsigned step, unsigned alt)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return;
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS || groove_pad_count(track))
        return;
    fm1_web_pause();
    pattern[track][step].drums =
        (uint16_t)((pattern[track][step].drums & ~GROOVE_STEP_ALT) | (alt ? GROOVE_STEP_ALT : 0U));
    fm1_web_resume();
}

/* Store ascending notes as one step. Returns -1 for bad input, -2 if the chord table is full. */
__attribute__((cold, minsize)) int groove_sequence_chord(unsigned track, unsigned step,
                                                         const uint8_t *notes, unsigned count,
                                                         unsigned velocity)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return -1;
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS || !count || count > CHORD_NOTES ||
        velocity > MIDI_VALUE_MAX)
        return -1;
    uint8_t chord[CHORD_NOTES] = {0};
    chord[0] = (uint8_t)count;
    for (unsigned i = 0; i < count; ++i)
        if (notes[i] > MIDI_VALUE_MAX || (i && notes[i] <= notes[i - 1]))
            return -1;
    for (unsigned i = 1; i < count; ++i)
        chord[i] = (uint8_t)(notes[i] - notes[0]);
    /* Reuse an equal chord from the table, else take an entry that no other step uses. */
    unsigned id = 0;
    if (count > 1) {
        for (unsigned i = 0; i < GROOVE_CHORDS; ++i)
            if (!memcmp(options.chord[i], chord, CHORD_NOTES)) {
                id = i + 1;
                break;
            }
        if (!id) {
            unsigned used = 0;
            for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
                if (!groove_pad_count(t))
                    for (unsigned s = 0; s < GROOVE_STEPS; ++s)
                        if (t != track || s != step) {
                            unsigned other = pattern[t][s].drums & CHORD_MASK;
                            if (other)
                                used |= 1U << (other - 1);
                        }
            for (unsigned i = 0; i < GROOVE_CHORDS; ++i)
                if (!(used & (1U << i))) {
                    id = i + 1;
                    break;
                }
            if (!id)
                return -2;
        }
    }
    groove_edit_checkpoint(UNDO_CHORD + track * GROOVE_STEPS + step);
    fm1_web_pause();
    if (id)
        memcpy(options.chord[id - 1], chord, CHORD_NOTES);
    pattern[track][step].note = notes[0];
    pattern[track][step].velocity = (uint8_t)velocity;
    pattern[track][step].drums = (uint16_t)((pattern[track][step].drums & ~CHORD_MASK) | id);
    fm1_web_resume();
    masks(track);
    groove_project_touch();
    return 0;
}
