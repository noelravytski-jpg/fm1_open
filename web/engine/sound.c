/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Modified 2026-10-17: retain undo history when voice allocation fails. */
#include "engine.h"
#include "synth_dx7.h"
#include "bass303.h"
#include "drum808.h"
#include "psg.h"
#include "pluck.h"
#include "sampledrum.h"
#include "mixer.h"
#include "internal.h"
#include "fm_patch.h"
#include "fixed.h"
#include <stdlib.h>
#include <string.h>

_Static_assert(FM1_SYNTH_API == 5, "FM1 synthesis API mismatch");
_Static_assert(PATCH_BYTES == SYNTH_DX7_EXPANDED_PATCH_BYTES, "DX7 patch size");

/* --- Names for stored and wire values --- */

/* groove_fm_controls.envelope holds an ADSR on FM tracks, the LFO on others. */
enum { ADSR_ATTACK, ADSR_DECAY, ADSR_SUSTAIN, ADSR_RELEASE, ADSR_SETTINGS };

enum { LFO_RATE, LFO_DEPTH, LFO_TARGET, LFO_WAVE, LFO_SETTINGS };

enum { LFO_VOLUME, LFO_PAN };

enum { LFO_TRIANGLE, LFO_SQUARE, LFO_SAW_UP, LFO_SAW_DOWN };

enum { ENVELOPE_MAX = 100, WAVE_HALF = 32768, WAVE_MAX = 65535 };

enum { PSG_MODE = 0, PSG_NOISE = 1, PSG_RELEASE = 3, PSG_MODES = 4 };

enum { PLUCK_DECAY = 0, PLUCK_BRIGHT = 1, PLUCK_RELEASE = 3 };

enum { SIMPLE_PARAMS = PSG_PARAMS, BASS303_WAVES = 2 };

_Static_assert(PSG_PARAMS == PLUCK_PARAMS, "PSG and pluck share their editing code");

enum {
    MIDI_NOTES = 128,
    MIDI_MAX = 127,
    MIDI_NOTE_OFF = 0x80,
    MIDI_NOTE_ON = 0x90,
    MIDI_CONTROL = 0xb0,
    MIDI_PROGRAM = 0xc0,
    MIDI_BEND = 0xe0,
    MIDI_SYSTEM = 0xf0,
    MIDI_SONG_POSITION = 0xf2,
    MIDI_CLOCK = 0xf8,
    MIDI_START = 0xfa,
    MIDI_CONTINUE = 0xfb,
    MIDI_STOP = 0xfc,
    MIDI_RESET = 0xff,
    MIDI_BEND_CENTER = 8192
};

/* Controller numbers. */
enum {
    CC_WHEEL = 1,
    CC_GLIDE = 5,
    CC_VOLUME = 7,
    CC_PAN = 10,
    CC_EXPRESSION = 11,
    CC_PEDAL = 64,
    CC_RESONANCE = 71,
    CC_RELEASE = 72,
    CC_CUTOFF = 74,
    CC_DECAY = 75,
    CC_REVERB = 91,
    CC_ALL_SOUND_OFF = 120,
    CC_RESET = 121,
    CC_ALL_NOTES_OFF = 123
};

/* "None" values; each belongs to one place and they are not interchangeable. */
enum {
    NO_NOTE = 255,     /* arpeggio[].note: nothing sounding */
    LOCK_UNUSED = 255, /* groove_parameter_lock.track */
    NO_PAD_NOTE = 128, /* a pad or key without a drum */
    TUNING_INVALID = -128
};

enum { PAN_CENTER = 64, DEFAULT_VOLUME = 100, DEFAULT_VELOCITY = 100, DEFAULT_NOTE = 60 };

enum { SEND_REVERB, SEND_DELAY, SENDS, SEND_MAX = 15, PRESET_SENDS = 209 };

enum { PRINTABLE_FIRST = ' ', PRINTABLE_LAST = '~' };

/* Undo tags. Each edit adds its track and parameter; quick repeats of one tag
 * collapse into a single undo step (groove_edit_checkpoint). */
enum {
    UNDO_SOURCE = 0x90000,
    UNDO_CONTROL = 0x91000,
    UNDO_MIX = 0x92000,
    UNDO_TONE = 0x93000,
    UNDO_FM_IMPORT = 0x94000,
    UNDO_FM_NAME = 0x95000,
    UNDO_FM = 0x96000,
    UNDO_ADSR = 0x97000,
    UNDO_ADSR_ENABLE = 0x98000,
    UNDO_OPERATOR = 0x99000,
    UNDO_MONO = 0x9a000,
    UNDO_EFFECTS = 0x9b000,
    UNDO_SENDS = 0x9c000,
    UNDO_LFO = 0x9c000,
    UNDO_ARP = 0x9d000,
    UNDO_TIMBRE = 0xb0000
};

/* --- Track state --- */

/* Each track owns one opaque engine; no DSP layout is part of the app. */
static struct source {
    union {
        void *ptr;
        synth_dx7_t *fm;
        bass303_bank_t *bass;
        drum808_kit_t *drums;
        psg_t *psg;
        pluck_t *pluck;
        sampledrum_t *sample;
    };

    void *allocation;
    uint8_t patch[PATCH_BYTES];
    /* Align the persistent array, not this type: a temporary source lives on
     * the control stack, whose ABI guarantees only natural pointer alignment. */
    uint8_t padding[32U - (2U * sizeof(void *) + PATCH_BYTES) % 32U];
} sources[GROOVE_TRACKS] __attribute__((aligned(32)));

_Static_assert(__alignof__(struct source) == __alignof__(void *), "natural source stack alignment");
_Static_assert(sizeof(struct source) % 32U == 0, "independent source cache lines");

static struct {
    uint8_t volume, program, modified, audible;
    struct groove_fm_controls controls;
    uint8_t gain_volume, type;
    int32_t gain;
    uint8_t sends[SENDS], expression, pan, padding[8];
} tracks[GROOVE_TRACKS] __attribute__((aligned(32)));

_Static_assert(sizeof tracks[0] == 32, "one cache line per track");

/* --- Track LFO (every engine except FM) --- */

/* Tracks advance independent LFO phases. Control edits hold the gate.
 * Non-FM controls.enabled marks rate/depth/target/wave in controls.envelope;
 * old projects leave it zero, so their sound and serialized values stay intact. */
static struct {
    uint32_t phase, increment;
    int32_t left, right;
    uint8_t wheel, padding[15];
} modulation[GROOVE_TRACKS] __attribute__((aligned(32)));

unsigned groove_lfo_rate(unsigned value)
{
    /* Squared, so that slow rates get most of the 0..100 range. */
    return 5U + 1995U * value * value / 10000U;
}

void groove_lfo_copy(unsigned track, uint8_t values[LFO_SETTINGS])
{
    static const uint8_t defaults[LFO_SETTINGS] = {[LFO_RATE] = 40};
    const struct groove_fm_controls *c = &tracks[track].controls;
    memcpy(values, c->enabled ? c->envelope : defaults, LFO_SETTINGS);
}

__attribute__((cold, minsize)) static void lfo_reset(unsigned track)
{
    uint8_t values[LFO_SETTINGS];
    groove_lfo_copy(track, values);
    modulation[track].phase = 0;
    modulation[track].wheel = 0;
    tracks[track].expression = MIDI_MAX;
    tracks[track].pan = PAN_CENTER;
    /* One LFO cycle is 2^32 phase units; the rate is in hundredths of Hz. */
    modulation[track].increment =
        (uint32_t)((UINT64_C(4294967296) * FM1_BLOCK_FRAMES * groove_lfo_rate(values[LFO_RATE])) /
                   (FM1_SAMPLE_RATE * 100U));
    modulation[track].left = modulation[track].right = FM_Q30_ONE;
}

/* Smooth the control-rate wave over each block, including depth-zero bypass.
 * Attenuation only: neither tremolo nor stereo balance increases the peak.
 * The dry stereo image and 808 send levels are retained. No voice parameters
 * are overwritten, so parameter locks and project snapshots remain stable. */
static FM1_DSP_CODE void lfo_render(unsigned track, int32_t *left, int32_t *right, int32_t *rev,
                                    int32_t *dly)
{
    const struct groove_fm_controls *c = &tracks[track].controls;
    if (tracks[track].type == GROOVE_DX7)
        return;
    unsigned depth = c->enabled ? c->envelope[LFO_DEPTH] : 0;
    unsigned target = c->enabled ? c->envelope[LFO_TARGET] : 0;
    unsigned wave = c->enabled ? c->envelope[LFO_WAVE] : 0;
    /* The wheel can deepen the saved LFO, never reduce it. */
    unsigned wheel = (modulation[track].wheel * 100U + 63U) / 127U;
    if (wheel > depth)
        depth = wheel;
    uint32_t phase = modulation[track].phase;
    modulation[track].phase += modulation[track].increment;
    /* Keep phase running while bypassed, without waveform or sample work. */
    if (!depth && modulation[track].left == FM_Q30_ONE && modulation[track].right == FM_Q30_ONE)
        return;
    unsigned level = phase >> 16; /* 0..WAVE_MAX, already a rising saw */
    switch (wave) {
    case LFO_TRIANGLE:
        level = level < WAVE_HALF ? level * 2U : (WAVE_MAX - level) * 2U;
        break;
    case LFO_SQUARE:
        level = level < WAVE_HALF ? 0 : WAVE_MAX;
        break;
    case LFO_SAW_DOWN:
        level = WAVE_MAX - level;
        break;
    }
    int32_t target_left = FM_Q30_ONE, target_right = FM_Q30_ONE;
    if (!target) { /* LFO_VOLUME */
        /* Full level times 16384 is almost one in Q30. */
        target_left -= (int32_t)((uint64_t)level * depth * 16384U / 100U);
        target_right = target_left;
    } else {
        /* Pan only attenuates the far side; 32768 turns Q15 into Q30. */
        int32_t balance = ((int32_t)level - WAVE_HALF) * (int32_t)depth / 100;
        if (balance > 0)
            target_left -= balance * 32768;
        else
            target_right += balance * 32768;
    }
    int32_t gain_left = modulation[track].left, gain_right = modulation[track].right;
    if (gain_left == FM_Q30_ONE && gain_right == FM_Q30_ONE && target_left == gain_left &&
        target_right == gain_right)
        return;
    int32_t step_left = (target_left - gain_left) / (int32_t)FM1_BLOCK_FRAMES;
    int32_t step_right = (target_right - gain_right) / (int32_t)FM1_BLOCK_FRAMES;
    for (unsigned i = 0; i < FM1_BLOCK_FRAMES; ++i) {
        gain_left += step_left;
        gain_right += step_right;
        left[i] = fm_mul30(left[i], gain_left);
        if (right)
            right[i] = fm_mul30(right[i], gain_right);
        if (rev && !target) {
            rev[i] = fm_mul30(rev[i], gain_left);
            dly[i] = fm_mul30(dly[i], gain_left);
        }
    }
    modulation[track].left = target_left;
    modulation[track].right = target_right;
}

/* Pan modulation needs two channels, also while its gains settle back. */
static FM1_DSP_CODE unsigned lfo_stereo(unsigned track)
{
    const struct groove_fm_controls *c = &tracks[track].controls;
    return tracks[track].type != GROOVE_DX7 && c->enabled &&
           ((c->envelope[LFO_TARGET] && (c->envelope[LFO_DEPTH] || modulation[track].wheel)) ||
            modulation[track].left != modulation[track].right);
}

/* --- Mute, solo and track roles --- */

/* Control-owned masks; per-track audible is published through the render gate. */
static unsigned mute_mask, solo_mask;
static uint8_t track_roles[GROOVE_TRACKS], input_channels[GROOVE_TRACKS];

/* Project row of a track whose role is Play or Off, kept until it is Normal. */
static struct dormant_track {
    struct groove_preset preset;
    struct groove_tuning tuning;
    uint8_t arp[2], mute, solo;
} *dormant[GROOVE_TRACKS];

static unsigned track_group(unsigned role), track_audible(unsigned track);
static void session_init(void);
static void session_mix_refresh(void);
static void session_project_row(unsigned track, const struct groove_project *p);
static void session_arp_apply(unsigned track, const uint8_t arp[2]);

/* --- Master level --- */

enum {
    ADC_MAX = 1023,
    ADC_EDGE = 4,   /* this close to an end counts as the end */
    ADC_JITTER = 4, /* smaller moves in between are noise */
    ADC_UNREAD = 0xffff
};

static volatile unsigned output_level;
static unsigned master_adc = ADC_UNREAD;

int groove_master_update(unsigned adc)
{
    if (adc > ADC_MAX)
        return 0;
    unsigned first = master_adc > ADC_MAX;
    unsigned distance = adc > master_adc ? adc - master_adc : master_adc - adc;
    if (!first && adc > ADC_EDGE && adc < ADC_MAX - ADC_EDGE && distance < ADC_JITTER)
        return 0;
    unsigned level = adc <= ADC_EDGE             ? 0U
                     : adc >= ADC_MAX - ADC_EDGE ? 127U
                                                 : (adc * 127U + 511U) / 1023U;
    unsigned changed = output_level != level;
    master_adc = adc;
    output_level = level;
    return !first && changed;
}

uint32_t groove_master_state(void)
{
    return master_adc | (output_level << 16);
}

unsigned fm1_engine_output_level(void)
{
    return output_level;
}

/* --- Notes held by keys and by the pattern --- */

/* Counts presses of each key: several inputs may hold the same note. */
static uint8_t live[GROOVE_TRACKS][MIDI_NOTES] __attribute__((aligned(32)));

static struct {
    uint8_t bits[MIDI_NOTES / 8], padding[16]; /* one bit per note the pattern holds */
} seq_note[GROOVE_TRACKS] __attribute__((aligned(32)));

/* Parameter locks are transient. Project/UI snapshots read the base value. */
static struct {
    uint8_t active, parameter, base, padding[29];
} parameter_lock[GROOVE_TRACKS] __attribute__((aligned(32)));

/* Reused by every track during one render pass. */
static struct {
    int32_t mono[FM1_BLOCK_FRAMES], mix[FM1_BLOCK_FRAMES], sends[FM1_BLOCK_FRAMES];
    int32_t right[FM1_BLOCK_FRAMES], mix_right[FM1_BLOCK_FRAMES], delay[FM1_BLOCK_FRAMES],
        reverb_bus[FM1_BLOCK_FRAMES], delay_bus[FM1_BLOCK_FRAMES];
} scratch;

/* --- Shared reverb and delay --- */

/* Effect settings are stored in the project. The panel edits one more: the
 * delay SYNC switch, which is part of the delay time code. */
enum {
    FX_REVERB_DECAY,
    FX_DELAY_TIME,
    FX_DELAY_FEEDBACK,
    FX_RETURN_LEVEL,
    FX_SETTINGS,
    FX_SYNC_SWITCH = FX_SETTINGS
};

enum {
    /* SYNC codes sit inside the range of FREE codes; FREE steps over them. */
    DELAY_SYNC_CODES = GROOVE_DELAY_LAST - GROOVE_DELAY_SYNC + 1,
    DELAY_FREE_10MS_LAST = 201 /* 10 ms steps up to here, then 20 ms */
};

static uint8_t effects_values[FX_SETTINGS] = {64, GROOVE_DELAY_DEFAULT, 48, 100};
static unsigned effects_tempo = 120, effects_delay;

unsigned groove_delay_ticks(void)
{
    return effects_delay;
}

/* Delay code to ticks of 8 samples: 5512.5 per second, 330750 per minute. */
__attribute__((noinline, cold, minsize)) static unsigned delay_ticks(unsigned value)
{
    if (value < GROOVE_DELAY_SYNC)
        return 166U + value * 14U; /* the original range, about 30 to 353 ms */
    if (value > GROOVE_DELAY_LAST) {
        unsigned ms = value <= DELAY_FREE_10MS_LAST ? (value - 101U) * 10U : (value - 151U) * 20U;
        return (ms * 441U + 40U) / 80U;
    }
    /* Note lengths in MIDI clocks, 24 to the quarter note: 1/32T up to 1/4. */
    static const uint8_t pulses[DELAY_SYNC_CODES] = {2, 3, 4, 6, 8, 9, 12, 18, 24};
    unsigned denominator = effects_tempo * 24U;
    unsigned ticks = (330750U * pulses[value - GROOVE_DELAY_SYNC] + denominator / 2U) / denominator;
    return ticks < FM1_FX_DELAY_SAMPLES ? ticks : FM1_FX_DELAY_SAMPLES - 1U;
}

/* Times are monotonic within each mode. Binary search needs at most eight
 * comparisons for FREE or four for SYNC, outside the audio gate. On a tie,
 * keep the lower code, including divisions clamped to the buffer limit. */
__attribute__((cold, minsize)) static unsigned delay_nearest(unsigned ticks, unsigned synced)
{
    unsigned best = ~0U, distance = ~0U, first = 0;
    unsigned end = synced ? DELAY_SYNC_CODES : GROOVE_DELAY_FREE_LAST + 1U - DELAY_SYNC_CODES;
    while (first < end) {
        unsigned middle = (first + end) / 2U;
        unsigned skipped = middle >= GROOVE_DELAY_SYNC ? DELAY_SYNC_CODES : 0U;
        unsigned value = synced ? GROOVE_DELAY_SYNC + middle : middle + skipped;
        unsigned candidate = delay_ticks(value);
        unsigned difference = candidate > ticks ? candidate - ticks : ticks - candidate;
        if (difference < distance || (difference == distance && value < best)) {
            distance = difference;
            best = value;
        }
        if (candidate < ticks)
            first = middle + 1U;
        else
            end = middle;
    }
    return best;
}

__attribute__((cold, minsize)) static void effects_poll(void)
{
    if (!groove_delay_synced(effects_values[FX_DELAY_TIME]))
        return;
    unsigned bpm = groove_tempo_current();
    if (!bpm || bpm == effects_tempo)
        return;
    effects_tempo = bpm; /* No division or audio gate work while BPM is unchanged. */
    unsigned ticks = delay_ticks(effects_values[FX_DELAY_TIME]);
    if (ticks == effects_delay)
        return;
    fm1_web_pause();
    effects_delay = ticks;
    fm1_fx_configure(effects_values, ticks);
    fm1_web_resume();
}

static unsigned stereo_enabled;

__attribute__((cold, minsize)) static void stereo_refresh(void)
{
    stereo_enabled = 0;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        if (lfo_stereo(t) || tracks[t].sends[SEND_REVERB] || tracks[t].sends[SEND_DELAY])
            stereo_enabled = 1;
        if (tracks[t].type != GROOVE_808 || !sources[t].ptr)
            continue;
        stereo_enabled |= drum808_kit_stereo(sources[t].drums);
    }
}

void groove_effects_get(uint8_t values[4])
{
    memcpy(values, effects_values, FX_SETTINGS);
}

void groove_sends_get(unsigned track, uint8_t values[2])
{
    memcpy(values, tracks[track].sends, SENDS);
}

__attribute__((cold, minsize)) void groove_sends_edit(unsigned track, unsigned parameter, int delta)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    if (track >= GROOVE_TRACKS || parameter >= SENDS || !delta)
        return;
    int old = tracks[track].sends[parameter];
    unsigned value = delta < -old             ? 0U
                     : delta > SEND_MAX - old ? SEND_MAX
                                              : (unsigned)(old + delta);
    if (value == (unsigned)old)
        return;
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_SENDS + track * 2U + parameter);
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
    fm1_web_pause();
    tracks[track].sends[parameter] = (uint8_t)value;
    stereo_refresh();
    fm1_web_resume();
}

void groove_effects_restore(const uint8_t values[4])
{
    memcpy(effects_values, values, FX_SETTINGS);
    /* A newly loaded project gets its own internal BPM until MIDI locks. */
    unsigned bpm = groove_tempo_current();
    effects_tempo = bpm ? bpm : groove_tempo_saved();
    effects_delay = delay_ticks(effects_values[FX_DELAY_TIME]);
    fm1_fx_configure(effects_values, effects_delay);
    fm1_fx_clear();
}

__attribute__((cold, minsize)) void groove_effects_edit(unsigned parameter, int delta)
{
    if (parameter > FX_SYNC_SWITCH || !delta)
        return;
    unsigned operation = parameter; /* Mode and time are distinct user edits. */
    unsigned old = effects_values[parameter == FX_SYNC_SWITCH ? FX_DELAY_TIME : parameter], value;
    if (parameter == FX_SYNC_SWITCH) {
        /* Turning right means SYNC, left FREE; keep the nearest audible time. */
        if (groove_delay_synced(old) == (delta > 0))
            return;
        unsigned bpm = groove_tempo_current();
        if (bpm)
            effects_tempo = bpm;
        value = delay_nearest(effects_delay, delta > 0);
        parameter = FX_DELAY_TIME;
    } else {
        int low = parameter == FX_DELAY_TIME && groove_delay_synced(old) ? GROOVE_DELAY_SYNC : 0;
        int high = low                          ? GROOVE_DELAY_LAST
                   : parameter == FX_DELAY_TIME ? GROOVE_DELAY_FREE_LAST - DELAY_SYNC_CODES
                                                : 127;
        int current = (int)old;
        /* FREE: close the gap left by the SYNC codes, step, open it again. */
        if (parameter == FX_DELAY_TIME && old > GROOVE_DELAY_LAST)
            current -= DELAY_SYNC_CODES;
        value = delta < low - current    ? (unsigned)low
                : delta > high - current ? (unsigned)high
                                         : (unsigned)(current + delta);
        if (parameter == FX_DELAY_TIME && !low && value >= GROOVE_DELAY_SYNC)
            value += DELAY_SYNC_CODES;
    }
    if (value != old) {
        groove_edit_checkpoint(UNDO_EFFECTS + operation);
        groove_project_touch();
        fm1_web_pause();
        effects_values[parameter] = (uint8_t)value;
        unsigned bpm = groove_tempo_current();
        if (bpm)
            effects_tempo = bpm;
        effects_delay = delay_ticks(effects_values[FX_DELAY_TIME]);
        fm1_fx_configure(effects_values, effects_delay);
        fm1_web_resume();
    }
}

/* --- Published status and edit snapshot --- */

#include <stdatomic.h>
#define STATUS_WORD _Atomic(uint32_t)

/* One word per track lets the panel read a consistent view without a lock.
 * Bit positions; the program is split, four low bits here and three on top. */
enum {
    STATUS_PROGRAM_LOW = 0,
    STATUS_VOLUME = 4,
    STATUS_LEVEL = 11,
    STATUS_READY = 18,
    STATUS_MODIFIED = 19,
    STATUS_TYPE = 20,
    STATUS_PROGRAM_HIGH = 23
};

static struct {
    STATUS_WORD word, edit_dirty;
    uint32_t padding[6];
} status[GROOVE_TRACKS] __attribute__((aligned(32)));

/* One control-owned snapshot serves the visible editor. Tone values use
 * the first 12 patch bytes. Refreshing/clearing dirty holds the render gate. */
static struct {
    uint8_t patch[PATCH_BYTES];
    struct groove_fm_controls controls;
    unsigned track, part; /* track ~0U: nothing copied yet */
} edit_snapshot;

/* --- Voice limits and render statistics --- */

static const uint8_t voice_capacity[GROOVE_SOURCES] = {
    [GROOVE_DX7] = GROOVE_VOICES,  [GROOVE_303] = BASS303_VOICES,
    [GROOVE_808] = GROOVE_DRUMS,   [GROOVE_PSG] = PSG_VOICES,
    [GROOVE_PLUCK] = PLUCK_VOICES, [GROOVE_SAMPLE] = SAMPLE_DRUM_VOICES,
};
static uint32_t render_capacity;

static FM1_DSP_CODE unsigned voice_limit(unsigned track, unsigned limit)
{
    if (!sources[track].ptr)
        return 0;
    switch (tracks[track].type) {
    case GROOVE_DX7:
        return synth_dx7_limit(sources[track].fm, limit);
    case GROOVE_303:
        return bass303_bank_limit(sources[track].bass, limit);
    case GROOVE_808:
        return drum808_kit_limit(sources[track].drums, limit);
    case GROOVE_PSG:
        return psg_limit(sources[track].psg, limit);
    case GROOVE_PLUCK:
        return pluck_limit(sources[track].pluck, limit);
    case GROOVE_SAMPLE:
        return sampledrum_limit(sources[track].sample, limit);
    default:
        return 0;
    }
}

static void audio_reset(void)
{
    render_capacity = 0;
    for (unsigned track = 0; track < GROOVE_TRACKS; ++track)
        (void)voice_limit(track, voice_capacity[tracks[track].type]);
    fm1_master_reset();
}

void groove_audio_stats(struct fm1_render_stats *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof *out);
    out->voice_capacity = render_capacity;
    out->master_gain = fm1_master_gain();
    /* One block of the 24 MHz render timer. */
    out->deadline_ticks = 24000000U * FM1_BLOCK_FRAMES / FM1_SAMPLE_RATE;
}

static FM1_DSP_CODE void publish(unsigned track, unsigned level)
{
    unsigned ready = sources[track].ptr != NULL;
    unsigned program = tracks[track].program;
    status[track].word = ((program & 15U) << STATUS_PROGRAM_LOW) |
                         ((program >> 4) << STATUS_PROGRAM_HIGH) |
                         ((unsigned)tracks[track].volume << STATUS_VOLUME) |
                         ((level > 127 ? 127 : level) << STATUS_LEVEL) | (ready << STATUS_READY) |
                         ((unsigned)tracks[track].modified << STATUS_MODIFIED) |
                         ((unsigned)tracks[track].type << STATUS_TYPE);
}

static FM1_DSP_CODE inline unsigned meter_level(uint32_t peak)
{
    unsigned level = peak >> 17; /* abs(Q24) * 128 */
    return level > 127 ? 127 : level;
}

FM1_DSP_CODE unsigned groove_source_type(unsigned track)
{
    return track < GROOVE_TRACKS ? tracks[track].type : GROOVE_SOURCES;
}

/* --- Arpeggiator --- */

enum { ARP_RATE, ARP_DIRECTION, ARP_RANGE, ARP_GATE, ARP_SWING, ARP_HOLD, ARP_SETTINGS };

enum { ARP_UP, ARP_DOWN, ARP_UP_DOWN, ARP_RANDOM };

enum {
    ARP_SWING_MAX = 50,
    ARP_SWING_MASK = 63, /* swing in the packed project byte */
    ARP_ALT = 128        /* velocity[] bit 7: pressed with alt tuning */
};

/* velocity[note] is nonzero for every key the pattern may use; held counts the
 * keys physically down, latched says that Hold still has a chord to play. */
static struct {
    uint8_t enabled, note, next, held, velocity[MIDI_NOTES];
    uint8_t rate, mode, octaves, gate, started, descending;
    uint8_t swing, hold, odd, latched;
    uint16_t tick;
    uint32_t phase, random;
    uint8_t padding[8];
} arpeggio[GROOVE_TRACKS] __attribute__((aligned(32)));

_Static_assert(sizeof arpeggio[0] == 160, "independent arpeggiator cache lines");

unsigned groove_arp_enabled(unsigned track)
{
    return track < GROOVE_TRACKS ? arpeggio[track].enabled : 0;
}

static FM1_DSP_CODE void arp_restart(unsigned t);

/* --- Tuning --- */

static struct groove_tuning tuning[GROOVE_TRACKS];
static uint8_t alt_hold[GROOVE_TRACKS]; /* live state, never saved */

int groove_tuning_set(unsigned track, const struct groove_tuning *t)
{
    if (track >= GROOVE_TRACKS || !t)
        return -1;
    for (unsigned i = 0; i < GROOVE_TUNING_KEYS; ++i)
        if (t->main[i] == TUNING_INVALID || t->alt[i] == TUNING_INVALID)
            return -2;
    tuning[track] = *t;
    return 0;
}

void groove_tuning_get(unsigned track, struct groove_tuning *t)
{
    if (!t)
        return;
    if (track < GROOVE_TRACKS)
        *t = tuning[track];
    else
        memset(t, 0, sizeof *t);
}

void groove_tuning_alt_hold(unsigned track, unsigned on)
{
    if (track < GROOVE_TRACKS)
        alt_hold[track] = on != 0;
}

/* The owner can validate once and copy the complete table atomically at a
 * command boundary; no per-track revalidation or unreachable partial failure. */
int groove_tuning_capture(struct groove_tuning t[GROOVE_TRACKS])
{
    if (!t)
        return -1;
    memcpy(t, tuning, sizeof tuning);
    return 0;
}

int groove_tuning_apply(const struct groove_tuning t[GROOVE_TRACKS])
{
    if (!t)
        return -1;
    if (memchr(t, TUNING_INVALID & 0xff, sizeof tuning))
        return -2;
    memcpy(tuning, t, sizeof tuning);
    return 0;
}

/* --- Playing notes --- */

/* Start or stop one pitched note in the track's engine. */
static FM1_DSP_CODE void engine_note(unsigned track, unsigned note, unsigned velocity, int cents)
{
    if (groove_source_type(track) == GROOVE_DX7) {
        uint8_t m[3] = {(uint8_t)(velocity ? MIDI_NOTE_ON : MIDI_NOTE_OFF), (uint8_t)note,
                        (uint8_t)velocity};
        if (sources[track].fm)
            (void)synth_dx7_midi_tuned(sources[track].fm, sources[track].patch, m, 3, cents);
    } else if (groove_source_type(track) == GROOVE_PSG) {
        if (sources[track].psg)
            psg_note(sources[track].psg, note, velocity, cents);
    } else if (groove_source_type(track) == GROOVE_PLUCK) {
        if (sources[track].pluck)
            pluck_note(sources[track].pluck, note, velocity, cents);
    } else {
        bass303_bank_t *b = sources[track].bass;
        if (!b)
            return;
        bass303_bank_note(b, tracks[track].controls.mono, note, velocity, cents);
    }
}

/* Where a note came from, the `sequenced` argument. */
enum { FROM_KEYS, FROM_PATTERN, FROM_ARP };

enum { MIDI_ONLY = 2 }; /* groove_midi_mode(): send, but do not play locally */

/* Live notes (sequenced == 0) take alt from the track's alt hold; sequenced and
 * arpeggiated notes pass the step's GROOVE_STEP_ALT through groove_note_ex. */
FM1_DSP_CODE void groove_note(unsigned track, unsigned note, unsigned velocity, int sequenced)
{
    groove_note_ex(track, note, velocity, sequenced,
                   !sequenced && track < GROOVE_TRACKS && alt_hold[track]);
}

FM1_DSP_CODE unsigned groove_alt_held(unsigned track)
{
    return track < GROOVE_TRACKS && alt_hold[track];
}

FM1_DSP_CODE void groove_note_ex(unsigned track, unsigned note, unsigned velocity, int sequenced,
                                 unsigned alt)
{
    if (track >= GROOVE_TRACKS || note > MIDI_MAX || velocity > MIDI_MAX)
        return;
    uint8_t *bits = &seq_note[track].bits[note >> 3];
    /* Live keys, pattern gates and arpeggiator gates share pitch ownership.
     * Releasing one source never cuts an identically pitched other source. */
    unsigned generated = (*bits & (1U << (note & 7U))) || arpeggio[track].note == note;
    unsigned local_sequence = groove_midi_mode(track) != MIDI_ONLY;
    unsigned held =
        (!arpeggio[track].enabled && live[track][note]) || (local_sequence && generated);
    if (sequenced == FROM_ARP)
        arpeggio[track].note = velocity ? (uint8_t)note : NO_NOTE;
    else if (sequenced) {
        if (velocity)
            *bits |= (uint8_t)(1U << (note & 7U));
        else
            *bits &= (uint8_t)~(1U << (note & 7U));
    } else if (velocity) {
        /* A fresh chord replaces the latched chord once every physical key
         * has been released. Duplicate presses still have separate owners. */
        if (arpeggio[track].enabled && arpeggio[track].hold && !arpeggio[track].held) {
            arp_restart(track);
            memset(arpeggio[track].velocity, 0, sizeof arpeggio[track].velocity);
            held = local_sequence && (*bits & (1U << (note & 7U)));
        }
        if (!live[track][note])
            ++arpeggio[track].held;
        if (live[track][note] < 255)
            ++live[track][note];
        arpeggio[track].velocity[note] = (uint8_t)(velocity | (alt ? ARP_ALT : 0U));
        arpeggio[track].latched = 1;
    } else if (live[track][note]) {
        --live[track][note];
        if (!live[track][note])
            --arpeggio[track].held;
        if (!live[track][note] && !arpeggio[track].hold) {
            arpeggio[track].velocity[note] = 0;
            if (arpeggio[track].note == note)
                arpeggio[track].note = NO_NOTE;
        }
    }
    unsigned next_generated = (*bits & (1U << (note & 7U))) || arpeggio[track].note == note;
    if ((!velocity || tracks[track].audible) &&
        (generated != next_generated || (sequenced && velocity && groove_pad_count(track))))
        groove_midi_note(track, note, next_generated ? velocity : 0);
    if (groove_pad_count(track)) {
        int drum = groove_pad_index(track, note);
        if (velocity && (!sequenced || local_sequence) && (sequenced || !arpeggio[track].enabled) &&
            drum >= 0 && sources[track].ptr) {
            if (groove_source_type(track) == GROOVE_SAMPLE)
                sampledrum_trigger(sources[track].sample, (unsigned)drum, velocity);
            else
                drum808_kit_trigger(sources[track].drums, drum, velocity);
        }
        return;
    }
    unsigned next =
        (!arpeggio[track].enabled && live[track][note]) || (local_sequence && next_generated);
    int cents = (alt ? tuning[track].alt : tuning[track].main)[note % GROOVE_TUNING_KEYS];
    if (!held && next)
        engine_note(track, note, velocity, cents);
    else if (held && !next)
        engine_note(track, note, 0, 0);
}

/* Silence the arpeggiator and start its pattern over; pressed keys remain. */
static FM1_DSP_CODE void arp_restart(unsigned t)
{
    if (arpeggio[t].note != NO_NOTE)
        groove_note(t, arpeggio[t].note, 0, FROM_ARP);
    arpeggio[t].next = arpeggio[t].started = arpeggio[t].descending = 0;
    arpeggio[t].tick = 0;
    arpeggio[t].phase = 0;
    arpeggio[t].odd = 0;
}

FM1_DSP_CODE void groove_arp_reset(unsigned clear_latch)
{
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        arp_restart(t);
        if (!clear_latch)
            continue;
        for (unsigned n = 0; n < MIDI_NOTES; ++n)
            if (!live[t][n])
                arpeggio[t].velocity[n] = 0;
        arpeggio[t].latched = arpeggio[t].held != 0;
    }
}

static __attribute__((cold, minsize)) void arp_defaults(void)
{
    memset(arpeggio, 0, sizeof arpeggio);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        arpeggio[t].note = NO_NOTE;
        arpeggio[t].rate = 2; /* 1/16, ascending, one octave, 50% gate. */
        arpeggio[t].gate = 1;
        arpeggio[t].random = 0x9e3779b9U ^ (t + 1U); /* any nonzero seed, different per track */
    }
}

__attribute__((cold, minsize)) void groove_project_arp_defaults(struct groove_project *p)
{
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        p->arp[t][0] = 2U | (1U << 6); /* 1/16, ascending, one octave, 50%. */
        p->arp[t][1] = 0;
    }
}

unsigned groove_arp_setting(unsigned t, unsigned parameter)
{
    if (t >= GROOVE_TRACKS)
        return 0;
    switch (parameter) {
    case ARP_RATE:
        return arpeggio[t].rate;
    case ARP_DIRECTION:
        return arpeggio[t].mode;
    case ARP_RANGE:
        return arpeggio[t].octaves;
    case ARP_GATE:
        return arpeggio[t].gate;
    case ARP_SWING:
        return arpeggio[t].swing;
    case ARP_HOLD:
        return arpeggio[t].hold;
    default:
        return 0;
    }
}

__attribute__((cold, minsize)) void groove_arp_edit(unsigned t, unsigned parameter, int delta)
{
    if (groove_track_role(t) == GROOVE_TRACK_OFF)
        return;
    if (t >= GROOVE_TRACKS || parameter >= ARP_SETTINGS || !delta)
        return;
    int value = (int)groove_arp_setting(t, parameter) + delta;
    int limit = parameter == ARP_SWING ? ARP_SWING_MAX : parameter == ARP_HOLD ? 1 : 3;
    if (value < 0)
        value = 0;
    if (value > limit)
        value = limit;
    if (value == (int)groove_arp_setting(t, parameter))
        return;
    if (track_roles[t] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_ARP + t * 8U + parameter);
    fm1_web_pause();
    arp_restart(t); /* Keep held keys; the next event uses the edited values. */
    if (parameter == ARP_RATE)
        arpeggio[t].rate = (uint8_t)value;
    if (parameter == ARP_DIRECTION)
        arpeggio[t].mode = (uint8_t)value;
    if (parameter == ARP_RANGE)
        arpeggio[t].octaves = (uint8_t)value;
    if (parameter == ARP_GATE)
        arpeggio[t].gate = (uint8_t)value;
    if (parameter == ARP_SWING)
        arpeggio[t].swing = (uint8_t)value;
    if (parameter == ARP_HOLD) {
        arpeggio[t].hold = (uint8_t)value;
        if (!value) {
            for (unsigned n = 0; n < MIDI_NOTES; ++n)
                if (!live[t][n])
                    arpeggio[t].velocity[n] = 0;
            arpeggio[t].latched = arpeggio[t].held != 0;
        }
    }
    fm1_web_resume();
    if (track_roles[t] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
}

/* End the sounding note and start the next one of the pattern. */
static FM1_DSP_CODE void arp_next(unsigned t)
{
    if (arpeggio[t].note != NO_NOTE)
        groove_note(t, arpeggio[t].note, 0, FROM_ARP);
    uint8_t notes[MIDI_NOTES];
    unsigned count = 0;
    unsigned octaves = groove_pad_count(t) ? 0 : arpeggio[t].octaves;
    /* Merge overlapping octave ranges, clip at MIDI 127, and never transpose
     * drum lanes. The list is bounded even with all input keys held. */
    for (unsigned pitch = 0; pitch < MIDI_NOTES; ++pitch)
        for (unsigned oct = 0; oct <= octaves && oct * 12 <= pitch; ++oct)
            if (arpeggio[t].velocity[pitch - oct * 12]) {
                notes[count++] = (uint8_t)pitch;
                break;
            }
    if (!count) {
        arp_restart(t);
        return;
    }
    unsigned index = arpeggio[t].next;
    unsigned mode = arpeggio[t].mode;
    if (!arpeggio[t].started)
        index = mode == ARP_DOWN ? count - 1 : 0;
    if (index >= count)
        index = mode == ARP_DOWN ? count - 1 : 0;
    if (mode == ARP_RANDOM) { /* xorshift32 */
        uint32_t r = arpeggio[t].random;
        r ^= r << 13;
        r ^= r >> 17;
        r ^= r << 5;
        arpeggio[t].random = r;
        index = r % count;
    }
    unsigned note = notes[index], velocity = DEFAULT_VELOCITY, alt = 0;
    /* The nearest pressed key, here or octaves below, gives velocity and tuning. */
    for (unsigned oct = 0; oct <= octaves && oct * 12 <= note; ++oct)
        if (arpeggio[t].velocity[note - oct * 12]) {
            velocity = arpeggio[t].velocity[note - oct * 12] & 127U;
            alt = arpeggio[t].velocity[note - oct * 12] >> 7;
            break;
        }
    groove_note_ex(t, note, velocity, FROM_ARP, alt);
    arpeggio[t].started = 1;
    if (mode == ARP_DOWN)
        index = index ? index - 1 : count - 1;
    else if (mode == ARP_UP_DOWN && count > 1) {
        /* Turn around at both ends without repeating the end note. */
        if (!index)
            arpeggio[t].descending = 0;
        if (index == count - 1)
            arpeggio[t].descending = 1;
        index = arpeggio[t].descending ? index - 1 : index + 1;
    } else
        index = (index + 1) % count;
    arpeggio[t].next = (uint8_t)index;
}

/* Length of the current step: MIDI clocks (external), or the units of phase,
 * where one clock is FM1_SAMPLE_RATE * 60. Swing lengthens every even step
 * and shortens the odd one that follows. */
static FM1_DSP_CODE unsigned arp_period(unsigned t, unsigned external)
{
    unsigned base = 24U >> arpeggio[t].rate; /* 1/4, 1/8, 1/16, 1/32 */
    unsigned shift = (base * arpeggio[t].swing + 50U) / 100U;
    if (shift > base / 2U)
        shift = base / 2U;
    if (!external) {
        base *= FM1_SAMPLE_RATE * 60U;
        shift = base / 100U * arpeggio[t].swing;
    }
    return arpeggio[t].odd ? base - shift : base + shift;
}

/* Internal clock: called once per audio block. */
FM1_DSP_CODE void groove_arp_render(unsigned tempo)
{
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        if (!arpeggio[t].enabled ||
            !(arpeggio[t].held || (arpeggio[t].hold && arpeggio[t].latched))) {
            arp_restart(t);
            continue;
        }
        unsigned period = arp_period(t, 0);
        if (!arpeggio[t].started) {
            arpeggio[t].phase = 0;
            arp_next(t);
        } else if (arpeggio[t].phase >= period) {
            arpeggio[t].phase -= period;
            arpeggio[t].odd ^= 1U;
            arp_next(t);
            period = arp_period(t, 0);
        }
        /* Gate 0..3 is 25, 50, 75 or 100% of the step. */
        if (arpeggio[t].phase >= period / 4U * (arpeggio[t].gate + 1U) &&
            arpeggio[t].note != NO_NOTE)
            groove_note(t, arpeggio[t].note, 0, FROM_ARP);
        arpeggio[t].phase += tempo * 24U * FM1_BLOCK_FRAMES;
    }
}

/* External clock: called once per MIDI clock, 24 to the quarter note. */
FM1_DSP_CODE void groove_arp_clock(void)
{
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        if (!arpeggio[t].enabled ||
            !(arpeggio[t].held || (arpeggio[t].hold && arpeggio[t].latched))) {
            arp_restart(t);
            continue;
        }
        unsigned period = arp_period(t, 1);
        if (!arpeggio[t].started) {
            arpeggio[t].tick = 0;
            arp_next(t);
        } else if (++arpeggio[t].tick >= period) {
            arpeggio[t].tick = 0;
            arpeggio[t].odd ^= 1U;
            arp_next(t);
            period = arp_period(t, 1);
        }
        if (arpeggio[t].tick >= (period * (arpeggio[t].gate + 1U) + 3U) / 4U &&
            arpeggio[t].note != NO_NOTE)
            groove_note(t, arpeggio[t].note, 0, FROM_ARP);
    }
}

unsigned groove_arp_test_note(unsigned t)
{
    return t < GROOVE_TRACKS ? arpeggio[t].note : NO_NOTE;
}

/* Stop everything on a track at once and forget all held notes. */
static FM1_DSP_CODE void panic(unsigned track)
{
    groove_midi_track_reset(track);
    alt_hold[track] = 0;
    modulation[track].wheel = 0;
    arpeggio[track].note = NO_NOTE;
    arpeggio[track].next = arpeggio[track].held = 0;
    arpeggio[track].started = arpeggio[track].descending = 0;
    arpeggio[track].phase = arpeggio[track].tick = 0;
    arpeggio[track].odd = arpeggio[track].latched = 0;
    memset(arpeggio[track].velocity, 0, sizeof arpeggio[track].velocity);
    memset(live[track], 0, sizeof live[track]);
    memset(seq_note[track].bits, 0, sizeof seq_note[track].bits);
    groove_lock_restore(track);
    if (!sources[track].ptr)
        return;
    if (groove_source_type(track) == GROOVE_DX7)
        fm1_dx7_panic(sources[track].fm);
    else if (groove_source_type(track) == GROOVE_303) {
        bass303_bank_t *b = sources[track].bass;
        bass303_bank_panic(b);
    } else if (groove_source_type(track) == GROOVE_PSG)
        psg_panic(sources[track].psg);
    else if (groove_source_type(track) == GROOVE_PLUCK)
        pluck_panic(sources[track].pluck);
    else if (groove_source_type(track) == GROOVE_SAMPLE)
        sampledrum_panic(sources[track].sample);
    else
        drum808_kit_panic(sources[track].drums);
}

/* Control task only, with rendering paused. Audio MIDI reset events use the
 * recording queue instead, preserving their order with preceding notes. */
static __attribute__((cold, minsize)) void control_panic(unsigned track)
{
    panic(track);
    groove_edit_track_reset(track);
}

__attribute__((cold, minsize)) void groove_arp_set(unsigned track, unsigned enabled)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    if (track >= GROOVE_TRACKS || enabled > 1 || enabled == arpeggio[track].enabled)
        return;
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_ARP + track * 8U + ARP_SETTINGS);
    fm1_web_pause();
    control_panic(track);
    arpeggio[track].enabled = (uint8_t)enabled;
    fm1_web_resume();
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
}

/* --- Engine parameters --- */

/* MIDI overrides only the addressed step-lock parameter. The caller owns the
 * audio lane or holds the render gate. */
static FM1_DSP_CODE void unlock_parameter(unsigned track, unsigned parameter)
{
    if (parameter_lock[track].active && parameter_lock[track].parameter == parameter)
        groove_lock_restore(track);
}

/* Keep panic's reset copy in sync, so stopping notes never discards edits. */
static FM1_DSP_CODE unsigned bass_parameter(unsigned track, unsigned parameter, unsigned value)
{
    bass303_bank_t *b = sources[track].bass;
    if (!b)
        return 0;
    unlock_parameter(track, parameter);
    if (bass303_bank_get(sources[track].bass, parameter) == value)
        return 0;
    bass303_bank_set(b, parameter, value);
    if (parameter == BASS303_WAVE)
        tracks[track].program = (uint8_t)value;
    tracks[track].modified = 1;
    status[track].edit_dirty = 1;
    return 1;
}

/* The same for PSG and pluck, which take plain numbered parameters. */
static FM1_DSP_CODE unsigned simple_parameter(unsigned track, unsigned parameter, unsigned value)
{
    if (!sources[track].ptr)
        return 0;
    unlock_parameter(track, parameter);
    unsigned psg = groove_source_type(track) == GROOVE_PSG;
    unsigned previous =
        psg ? psg_get(sources[track].psg, parameter) : pluck_get(sources[track].pluck, parameter);
    if (previous == value)
        return 0;
    if (psg) {
        psg_set(sources[track].psg, parameter, value);
        if (parameter == PSG_MODE)
            tracks[track].program = (uint8_t)value;
    } else
        pluck_set(sources[track].pluck, parameter, value);
    tracks[track].modified = 1;
    status[track].edit_dirty = 1;
    return 1;
}

/* --- MIDI input --- */

/* Play one valid channel message on a track. Returns nonzero when it changed a
 * value that a project stores. */
static FM1_DSP_CODE unsigned message(unsigned track, const uint8_t *m, size_t n)
{
    unsigned type = m[0] & 0xf0U, changed = 0;
    if (type == MIDI_NOTE_ON || type == MIDI_NOTE_OFF) {
        groove_note(track, m[1], type == MIDI_NOTE_ON ? m[2] : 0, FROM_KEYS);
        return 0;
    }
    if (type == MIDI_CONTROL && m[1] == CC_RESET) {
        modulation[track].wheel = 0;
        tracks[track].expression = MIDI_MAX;
        tracks[track].pan = PAN_CENTER;
    }
    if (type == MIDI_PROGRAM) {
        groove_lock_restore(track);
        if (groove_source_type(track) == GROOVE_DX7) {
            /* A new patch starts with every operator on and no ADSR override. */
            panic(track);
            tracks[track].program = m[1] % FM1_FM_PROGRAMS;
            tracks[track].modified = 0;
            groove_fm_program(sources[track].patch, tracks[track].program);
            memset(&tracks[track].controls, 0, sizeof tracks[track].controls);
            tracks[track].controls.envelope[ADSR_SUSTAIN] = ENVELOPE_MAX;
            if (sources[track].fm) {
                synth_dx7_set_operator_mask(sources[track].fm, ALL_OPERATORS);
                synth_dx7_set_adsr(sources[track].fm, 0, 0, 0, ENVELOPE_MAX, 0);
                synth_dx7_set_poly_mode(sources[track].fm, 0);
                synth_dx7_lfo_reset(sources[track].fm, sources[track].patch);
            }
            status[track].edit_dirty = 1;
            changed = 1;
        } else if (groove_source_type(track) == GROOVE_303)
            changed = bass_parameter(track, BASS303_WAVE, m[1] & 1U);
        else if (groove_source_type(track) == GROOVE_PSG)
            changed = simple_parameter(track, PSG_MODE, m[1] & 3U);
    } else if (type == MIDI_CONTROL && m[1] == CC_VOLUME) {
        if (groove_source_type(track) == GROOVE_808)
            unlock_parameter(track, 0); /* the 808 locks only its volume */
        changed = tracks[track].volume != m[2];
        tracks[track].volume = m[2];
    } else if (type == MIDI_CONTROL && (m[1] == CC_PAN || m[1] == CC_EXPRESSION)) {
        if (m[1] == CC_PAN)
            tracks[track].pan = m[2];
        else
            tracks[track].expression = m[2];
    } else if (type == MIDI_CONTROL && m[1] == CC_REVERB) {
        unsigned send = (m[2] * 15U + 63U) / 127U; /* 0..127 to 0..SEND_MAX, rounded */
        changed = tracks[track].sends[SEND_REVERB] != send;
        tracks[track].sends[SEND_REVERB] = (uint8_t)send;
    } else if (type == MIDI_CONTROL && m[1] == CC_ALL_SOUND_OFF)
        panic(track);
    else if (type == MIDI_CONTROL && m[1] == CC_ALL_NOTES_OFF && arpeggio[track].enabled) {
        /* The arpeggiator owns the sounding note: stop it and forget the chord. */
        arp_restart(track);
        memset(live[track], 0, sizeof live[track]);
        memset(arpeggio[track].velocity, 0, sizeof arpeggio[track].velocity);
        arpeggio[track].latched = 0;
        arpeggio[track].held = arpeggio[track].next = 0;
    } else if (type == MIDI_CONTROL && m[1] == CC_ALL_NOTES_OFF && !groove_pad_count(track)) {
        /* Release the keys only; notes the pattern still holds keep sounding. */
        arpeggio[track].held = 0;
        for (unsigned note = 0; note < MIDI_NOTES; ++note)
            if (live[track][note]) {
                live[track][note] = 0;
                arpeggio[track].velocity[note] = 0;
                if (!(seq_note[track].bits[note >> 3] & (1U << (note & 7U))))
                    engine_note(track, note, 0, 0);
            }
    } else if (type == MIDI_CONTROL && m[1] == CC_WHEEL &&
               groove_source_type(track) != GROOVE_DX7 && groove_source_type(track) != GROOVE_303) {
        /* Live wheel depth is channel-local and never changes the saved LFO. */
        modulation[track].wheel = m[2];
    } else if (groove_source_type(track) == GROOVE_PSG) {
        /* Noise has 32 steps, so the cutoff controller loses its two low bits. */
        if (type == MIDI_CONTROL && (m[1] == CC_CUTOFF || m[1] == CC_RELEASE))
            changed = simple_parameter(track, m[1] == CC_CUTOFF ? PSG_NOISE : PSG_RELEASE,
                                       m[1] == CC_CUTOFF ? m[2] >> 2 : m[2]);
        else if (sources[track].psg)
            psg_midi(sources[track].psg, m);
    } else if (groove_source_type(track) == GROOVE_PLUCK) {
        if (type == MIDI_CONTROL && (m[1] == CC_DECAY || m[1] == CC_CUTOFF || m[1] == CC_RELEASE))
            changed = simple_parameter(track,
                                       m[1] == CC_DECAY    ? PLUCK_DECAY
                                       : m[1] == CC_CUTOFF ? PLUCK_BRIGHT
                                                           : PLUCK_RELEASE,
                                       m[2]);
        else if (sources[track].pluck)
            pluck_midi(sources[track].pluck, m);
    } else if (groove_source_type(track) == GROOVE_DX7) {
        if (sources[track].fm)
            (void)synth_dx7_midi(sources[track].fm, sources[track].patch, m, n);
    } else if (groove_source_type(track) == GROOVE_303 && type == MIDI_BEND &&
               sources[track].bass) {
        /* Full bend is two semitones in Q16. */
        int bend = (int)m[1] + ((int)m[2] << 7) - MIDI_BEND_CENTER;
        bass303_bank_bend(sources[track].bass, bend * 16);
    } else if (groove_source_type(track) == GROOVE_303 && type == MIDI_CONTROL &&
               sources[track].bass) {
        bass303_bank_t *b = sources[track].bass;
        int parameter = -1;
        switch (m[1]) {
        case CC_WHEEL:
            parameter = BASS303_ENVMOD;
            break;
        case CC_GLIDE:
            parameter = BASS303_SLIDE;
            break;
        case CC_RESONANCE:
            parameter = BASS303_RESO;
            break;
        case CC_CUTOFF:
            parameter = BASS303_CUTOFF;
            break;
        case CC_DECAY:
            parameter = BASS303_DECAY;
            break;
        case CC_PEDAL:
            bass303_bank_pedal(b, tracks[track].controls.mono, m[2] >= 64);
            break;
        case CC_RESET:
            bass303_bank_bend(b, 0);
            bass303_bank_pedal(b, tracks[track].controls.mono, 0);
            break;
        }
        if (parameter >= 0)
            changed = bass_parameter(track, (unsigned)parameter, m[2]);
    }
    publish(track, 0);
    return changed;
}

/* A complete short message on one channel; malformed data never reaches DSP. */
static FM1_DSP_CODE inline int demo_message(const uint8_t *m, size_t n, unsigned channel)
{
    if (!m || !n)
        return 0;
    if (m[0] == MIDI_RESET)
        return n == 1;
    if (m[0] < MIDI_NOTE_OFF || m[0] >= MIDI_SYSTEM || (m[0] & 15u) != channel)
        return 0;
    /* Program change and channel pressure carry one data byte, the rest two. */
    unsigned want = (m[0] & 0xe0u) == 0xc0u ? 2u : 3u;
    if (n != want)
        return 0;
    for (size_t i = 1; i < n; ++i)
        if (m[i] & 0x80u)
            return 0;
    return 1;
}

/* Entry for all MIDI: clock and transport first, then every track that listens. */
static FM1_DSP_CODE void midi(const uint8_t *m, size_t n)
{
    if (!m || !n)
        return;
    if (n == 1 && m[0] == MIDI_CLOCK) {
        groove_sequence_clock();
        return;
    }
    if (n == 3 && m[0] == MIDI_SONG_POSITION && !(m[1] & 0x80) && !(m[2] & 0x80)) {
        groove_sequence_position((unsigned)m[1] | ((unsigned)m[2] << 7));
        return;
    }
    if (n == 1 &&
        (m[0] == MIDI_START || m[0] == MIDI_CONTINUE || m[0] == MIDI_STOP || m[0] == MIDI_RESET)) {
        groove_sequence_transport(m[0]);
        if (m[0] == MIDI_RESET) {
            groove_record_midi(m, n);
            fm1_fx_clear();
            for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
                panic(t);
        }
        return;
    }
    unsigned channel = m[0] & 15U;
    if (!demo_message(m, n, channel))
        return;
    for (unsigned track = 0; track < GROOVE_TRACKS; ++track) {
        if (track_roles[track] == GROOVE_TRACK_OFF || input_channels[track] != channel)
            continue;
        /* Record under the track's own channel, whatever channel it listens to. */
        uint8_t routed[3] = {(uint8_t)((m[0] & 0xf0U) | groove_channel(track)), n > 1 ? m[1] : 0,
                             n > 2 ? m[2] : 0};
        groove_record_midi(routed, n);
        if (message(track, m, n) && track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_edit_midi_changed();
    }
}

static int32_t source_gain(unsigned type, unsigned volume)
{
    /* Q29 permits the calibrated 303 maximum gain of exactly 2.0. */
    static const unsigned twice_divisor[GROOVE_SOURCES] = {
        [GROOVE_DX7] = 508,   /* full volume is 0.5 */
        [GROOVE_303] = 127,   /* 2.0 */
        [GROOVE_808] = 1016,  /* 0.25 */
        [GROOVE_PSG] = 508,   /* 0.5 */
        [GROOVE_PLUCK] = 508, /* 0.5 */
        [GROOVE_SAMPLE] = 254 /* 1.0 */
    };
    return (int32_t)(((uint64_t)volume << 30) / twice_divisor[type]);
}

/* --- Creating and replacing engines --- */

/* Constructors/destructors run before audio starts or under the render gate. */
__attribute__((cold, minsize)) static void source_reset(struct source *s, unsigned type)
{
    if (type == GROOVE_DX7) {
        synth_dx7_reset(s->fm);
        synth_dx7_set_pitch_bend_range(s->fm, 2, 2);
    } else if (type == GROOVE_303) {
        bass303_bank_init(s->bass);
    } else if (type == GROOVE_PSG)
        psg_init(s->psg);
    else if (type == GROOVE_PLUCK)
        pluck_init(s->pluck);
    else if (type == GROOVE_SAMPLE)
        sampledrum_init(s->sample);
    else
        drum808_kit_init(s->drums);
}

__attribute__((cold, minsize)) static int source_create(struct source *s, unsigned type,
                                                        unsigned program)
{
    memset(s, 0, sizeof *s);
    if (type == GROOVE_DX7) {
        groove_fm_program(s->patch, program);
        s->fm = synth_dx7_create(GROOVE_VOICES, FM1_SAMPLE_RATE, FM1_BLOCK_FRAMES);
        if (s->fm) {
            synth_dx7_lfo_reset(s->fm, s->patch);
            synth_dx7_set_pitch_bend_range(s->fm, 2, 2);
        }
    } else {
        size_t size = type == GROOVE_303      ? bass303_bank_size()
                      : type == GROOVE_808    ? drum808_kit_size()
                      : type == GROOVE_PSG    ? psg_size()
                      : type == GROOVE_SAMPLE ? sampledrum_size()
                                              : pluck_size();
        /* calloc does not promise the engine's alignment: overallocate, round up. */
        const size_t mask = FM1_SYNTH_ALIGNMENT - 1U;
        s->allocation = calloc(1, size + mask);
        if (!s->allocation)
            return -1;
        s->ptr = (void *)(((uintptr_t)s->allocation + mask) & ~(uintptr_t)mask);
        source_reset(s, type);
    }
    return s->ptr ? 0 : -1;
}

__attribute__((cold, minsize)) static void source_dispose(void *ptr, void *allocation,
                                                          unsigned type)
{
    if (type == GROOVE_DX7 && ptr)
        synth_dx7_destroy(ptr);
    free(allocation);
}

__attribute__((cold, minsize)) static void source_destroy(unsigned track)
{
    source_dispose(sources[track].ptr, sources[track].allocation, tracks[track].type);
}

__attribute__((cold, minsize)) int groove_source_set(unsigned track, unsigned type)
{
    if (track >= GROOVE_TRACKS || type >= GROOVE_SOURCES || track_roles[track] == GROOVE_TRACK_OFF)
        return -1;
    if (tracks[track].type == type && sources[track].ptr)
        return 0;
    struct source next;
    unsigned old_pads = groove_pad_count(track);
    fm1_web_pause();
    /* A failed allocation leaves the previous source and its notes intact. */
    if (source_create(&next, type, 0)) {
        fm1_web_resume();
        return -1;
    }
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_SOURCE + track);
    control_panic(track);
    source_destroy(track);
    sources[track] = next;
    arpeggio[track].enabled = 0;
    tracks[track].type = (uint8_t)type;
    tracks[track].program = tracks[track].modified = 0;
    memset(&tracks[track].controls, 0, sizeof tracks[track].controls);
    tracks[track].controls.envelope[ADSR_SUSTAIN] = ENVELOPE_MAX;
    lfo_reset(track);
    tracks[track].gain_volume = tracks[track].volume;
    tracks[track].gain = source_gain(type, tracks[track].volume);
    status[track].edit_dirty = 1;
    if (track_roles[track] == GROOVE_TRACK_NORMAL) {
        /* Drum cells and note cells mean different things: start empty. */
        if (!!old_pads != !!groove_pad_count(track)) {
            struct groove_step cells[GROOVE_STEPS] = {{0}};
            for (unsigned i = 0; i < GROOVE_STEPS; ++i)
                cells[i].note = groove_pad_count(track) ? 0 : DEFAULT_NOTE;
            groove_sequence_replace(track, 0, cells, GROOVE_STEPS);
        }
        /* Parameter locks name parameters of the old engine: drop them. */
        struct groove_sequence_options options;
        groove_sequence_options_copy(&options);
        for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
            if (options.lock[i].track == track)
                options.lock[i].track = LOCK_UNUSED;
        groove_sequence_options_set(&options);
    }
    groove_sequence_source_changed(track);
    stereo_refresh();
    publish(track, 0);
    fm1_web_resume();
    return 0;
}

/* --- Start-up and control loop --- */

__attribute__((cold, minsize)) void fm1_web_init(void)
{
    groove_midi_init();
    output_level = 0;
    master_adc = ADC_UNREAD;
    memset(tuning, 0, sizeof tuning);
    memset(alt_hold, 0, sizeof alt_hold);
    groove_fm_library_init();
    session_init();
    arp_defaults();
    memset(live, 0, sizeof live);
    memset(seq_note, 0, sizeof seq_note);
    memset(parameter_lock, 0, sizeof parameter_lock);
    mute_mask = (1U << 5) | (1U << 6); /* the two expansion tracks */
    solo_mask = 0;
    edit_snapshot.track = ~0U;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        /* Six ready-to-play sources, plus two muted expansion tracks.
         * Keep the 808 on MIDI channel 10. Every track can change its type. */
        static const uint8_t types[GROOVE_TRACKS] = {GROOVE_DX7,   GROOVE_303,    GROOVE_PSG,
                                                     GROOVE_PLUCK, GROOVE_SAMPLE, GROOVE_DX7,
                                                     GROOVE_303,   GROOVE_808};
        unsigned type = types[t];
        unsigned program = 0;
        source_destroy(t);
        tracks[t].type = (uint8_t)type;
        (void)source_create(&sources[t], type, program);
        tracks[t].program = (uint8_t)program;
        tracks[t].volume = tracks[t].gain_volume = DEFAULT_VOLUME;
        tracks[t].gain = source_gain(type, DEFAULT_VOLUME);
        tracks[t].modified = 0;
        tracks[t].sends[SEND_REVERB] = tracks[t].sends[SEND_DELAY] = 0;
        tracks[t].audible = !(mute_mask & (1U << t));
        memset(&tracks[t].controls, 0, sizeof tracks[t].controls);
        tracks[t].controls.envelope[ADSR_SUSTAIN] = ENVELOPE_MAX;
        lfo_reset(t);
        status[t].edit_dirty = 1;
        publish(t, 0);
    }
    audio_reset();
    groove_sequence_init();
    groove_clock_set(GROOVE_CLOCK_INTERNAL);
    const uint8_t default_effects[FX_SETTINGS] = {64, GROOVE_DELAY_DEFAULT, 48, 100};
    groove_effects_restore(default_effects);
    stereo_refresh();
    groove_edit_init();
    groove_samples_init();
    groove_project_init();
    groove_transfer_init();
    groove_screen_init();
}

void fm1_web_tick(void)
{
    fm1_control_request();
}

__attribute__((cold, minsize)) void groove_samples_stop(void)
{
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (tracks[t].type == GROOVE_SAMPLE && sources[t].ptr)
            control_panic(t);
}

void fm1_web_control(void)
{
    groove_midi_poll();
    groove_samples_poll();
    groove_project_poll();
    groove_transfer_poll();
    groove_edit_poll();
    groove_screen_control();
    effects_poll();
}

void fm1_web_midi(const uint8_t *message, size_t bytes)
{
    midi(message, bytes);
}

/* --- Rendering --- */

static FM1_DSP_CODE inline int32_t track_gain(unsigned track)
{
    /* Audio owns this cache. A burst of CC7 messages needs at most one
     * calculation per audible track and block; muted tracks defer it. */
    if (!tracks[track].audible)
        return 0;
    if (tracks[track].gain_volume != tracks[track].volume) {
        tracks[track].gain_volume = tracks[track].volume;
        tracks[track].gain = source_gain(tracks[track].type, tracks[track].gain_volume);
    }
    return tracks[track].expression == MIDI_MAX
               ? tracks[track].gain
               : (int32_t)((int64_t)tracks[track].gain * tracks[track].expression / MIDI_MAX);
}

/* Full path: pan, stereo engines, sends and effects. The 808 is the only engine
 * that renders its own right channel and send buses. */
static FM1_DSP_CODE void render_stereo(int32_t *out)
{
    int32_t *left = scratch.mono, *right = scratch.right;
    int32_t *rev = scratch.sends, *dly = scratch.delay;
    int32_t *mix = scratch.mix, *mix_right = scratch.mix_right;
    memset(mix, 0, sizeof scratch.mix);
    memset(mix_right, 0, sizeof scratch.mix_right);
    memset(scratch.reverb_bus, 0, sizeof scratch.reverb_bus);
    memset(scratch.delay_bus, 0, sizeof scratch.delay_bus);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        unsigned type = tracks[t].type, peak = 0;
        if (!sources[t].ptr) {
            publish(t, 0);
            continue;
        }
        if (type == GROOVE_DX7 || type == GROOVE_808)
            memset(left, 0, sizeof scratch.mono);
        if (type == GROOVE_DX7)
            synth_dx7_render(sources[t].fm, left, FM1_BLOCK_FRAMES);
        else if (type == GROOVE_303)
            bass303_bank_render(sources[t].bass, tracks[t].controls.mono, left, rev);
        else if (type == GROOVE_PSG)
            psg_render(sources[t].psg, left, FM1_BLOCK_FRAMES);
        else if (type == GROOVE_PLUCK)
            pluck_render(sources[t].pluck, left, FM1_BLOCK_FRAMES);
        else if (type == GROOVE_SAMPLE)
            sampledrum_render(sources[t].sample, left, FM1_BLOCK_FRAMES);
        else {
            memset(right, 0, sizeof scratch.right);
            memset(rev, 0, sizeof scratch.sends);
            memset(dly, 0, sizeof scratch.delay);
            drum808_kit_render_st(sources[t].drums, left, right, rev, dly);
        }
        unsigned modulated = lfo_stereo(t);
        if (modulated && type != GROOVE_808)
            memcpy(right, left, sizeof scratch.right);
        lfo_render(t, left, type == GROOVE_808 || modulated ? right : NULL,
                   type == GROOVE_808 ? rev : NULL, dly);
        int32_t gain = track_gain(t);
        if (gain != 0) {
            if (type != GROOVE_808 && !modulated && tracks[t].pan == PAN_CENTER) {
                /* Mono tracks share their gain and meter calculation. The
                 * two destination sums still saturate independently. */
                peak = fm1_mix_mono_stereo128(mix, mix_right, left, gain);
            } else {
                unsigned pan = tracks[t].pan;
                /* Panning attenuates the far side and leaves the near one at full gain. */
                int32_t left_gain =
                    pan <= PAN_CENTER
                        ? gain
                        : (int32_t)((int64_t)gain * (127U - pan) / (MIDI_MAX - PAN_CENTER));
                int32_t right_gain =
                    pan >= PAN_CENTER ? gain : (int32_t)((int64_t)gain * pan / PAN_CENTER);
                peak = fm1_mix128(mix, left, left_gain, 1);
                unsigned right_peak = fm1_mix128(
                    mix_right, type == GROOVE_808 || modulated ? right : left, right_gain, 1);
                if (right_peak > peak)
                    peak = right_peak;
                /* Send buses do not publish meters. Keep only scale/add. */
                if (type == GROOVE_808) {
                    fm1_send128(scratch.reverb_bus, rev, gain);
                    fm1_send128(scratch.delay_bus, dly, gain);
                }
            }
        }
        if (gain && (tracks[t].sends[SEND_REVERB] || tracks[t].sends[SEND_DELAY])) {
            /* Post-fader sends follow mute/solo and track modulation. For stereo
             * tracks, feed their average without changing the dry stereo mix. */
            if (type == GROOVE_808 || modulated)
                for (unsigned i = 0; i < FM1_BLOCK_FRAMES; ++i)
                    left[i] = left[i] / 2 + right[i] / 2;
            if (tracks[t].sends[SEND_REVERB])
                fm1_send128(scratch.reverb_bus, left,
                            (int32_t)((int64_t)gain * tracks[t].sends[SEND_REVERB] / SEND_MAX));
            if (tracks[t].sends[SEND_DELAY])
                fm1_send128(scratch.delay_bus, left,
                            (int32_t)((int64_t)gain * tracks[t].sends[SEND_DELAY] / SEND_MAX));
        }
        publish(t, meter_level(peak));
    }
    fm1_fx_render(mix, mix_right, scratch.reverb_bus, scratch.delay_bus);
    fm1_bus_output128(out, mix, mix_right);
}

/* Render one block; songs without stereo or effects take the cheaper mono path. */
static FM1_DSP_CODE void render(int32_t *out, unsigned frames)
{
    if (frames != FM1_BLOCK_FRAMES) {
        memset(out, 0, frames * 2U * sizeof *out);
        return;
    }
    groove_sequence_render();
    unsigned stereo = stereo_enabled || fm1_fx_active();
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        stereo |= lfo_stereo(t) || tracks[t].pan != PAN_CENTER || tracks[t].sends[SEND_REVERB] ||
                  tracks[t].sends[SEND_DELAY];
    if (stereo) {
        render_stereo(out);
        return;
    }
    int32_t *mono = scratch.mono, *mix = scratch.mix, *sends = scratch.sends;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        unsigned type = tracks[t].type, peak = 0;
        /* Melodic C engines overwrite; DX7 and 808 add to the buffer. */
        if (type == GROOVE_DX7 || type == GROOVE_808 || !sources[t].ptr)
            memset(mono, 0, sizeof scratch.mono);
        if (sources[t].ptr) {
            if (type == GROOVE_DX7)
                synth_dx7_render(sources[t].fm, mono, FM1_BLOCK_FRAMES);
            else if (type == GROOVE_303)
                bass303_bank_render(sources[t].bass, tracks[t].controls.mono, mono, sends);
            else if (type == GROOVE_PSG)
                psg_render(sources[t].psg, mono, FM1_BLOCK_FRAMES);
            else if (type == GROOVE_PLUCK)
                pluck_render(sources[t].pluck, mono, FM1_BLOCK_FRAMES);
            else if (type == GROOVE_SAMPLE)
                sampledrum_render(sources[t].sample, mono, FM1_BLOCK_FRAMES);
            else {
                /* Dry mix: the two unused send buses may share scratch. */
                memset(sends, 0, sizeof scratch.sends);
                drum808_kit_render(sources[t].drums, mono, sends, sends);
            }
        }
        lfo_render(t, mono, NULL, NULL, NULL);
        int32_t gain = track_gain(t);
        /* Muted/zero-volume tracks still advance their DSP above. Their
         * samples need no scaling, summing or peak scan, and cannot inject
         * unwanted samples into another track's mix. */
        if (gain == 0 || !sources[t].ptr) {
            if (t == 0)
                memset(mix, 0, sizeof scratch.mix);
            publish(t, 0);
            continue;
        }
        /* Mix tracks in order and quantize the completed bus once. */
        peak = fm1_mix128(mix, mono, gain, t != 0);
        publish(t, meter_level(peak));
    }
    /* Convert the completed mix to interleaved stereo. */
    fm1_bus_output128(out, mix, mix);
}

int fm1_engine_render(int32_t *output, unsigned frames)
{
    if (!output || frames != FM1_BLOCK_FRAMES)
        return -1;
    render(output, frames);
    groove_sequence_click(output, frames);
    render_capacity = 0;
    for (unsigned track = 0; track < GROOVE_TRACKS; ++track)
        render_capacity += voice_capacity[tracks[track].type];
    fm1_master_process128(output);
    return 0;
}

void fm1_engine_pause(void)
{
    fm1_web_pause();
}

void fm1_engine_resume(void)
{
    fm1_web_resume();
}

void fm1_engine_stop(void)
{
    groove_sequence_transport(MIDI_STOP);
}

/* --- Panel edits: program, volume, cutoff, mix --- */

static __attribute__((noinline)) unsigned adjust_value(unsigned value, int delta, unsigned limit)
{
    /* Compare before adding so even INT_MIN/INT_MAX increments are bounded. */
    int room_down = -(int)value, room_up = (int)limit - (int)value;
    if (delta < room_down)
        return 0;
    if (delta > room_up)
        return limit;
    return (unsigned)((int)value + delta);
}

/* Edit the saved value even while a sequencer lock supplies a temporary one.
 * Call under the audio gate so the value and lock metadata agree. */
static unsigned edit_base(unsigned track, unsigned parameter, unsigned value)
{
    return parameter_lock[track].active && parameter_lock[track].parameter == parameter
               ? parameter_lock[track].base
               : value;
}

__attribute__((cold, minsize)) void groove_control_edit(unsigned track, int program_steps,
                                                        int volume_steps, int cutoff_steps)
{
    if (track >= GROOVE_TRACKS || track_roles[track] == GROOVE_TRACK_OFF)
        return;
    unsigned type = groove_source_type(track);
    int count = type == GROOVE_DX7   ? FM1_FM_PROGRAMS
                : type == GROOVE_PSG ? PSG_MODES
                : type == GROOVE_303 ? BASS303_WAVES
                                     : 1;
    program_steps %= count; /* a full turn changes nothing */
    if (!program_steps && !volume_steps && (!cutoff_steps || type != GROOVE_303))
        return;
    fm1_web_pause();
    unsigned volume = tracks[track].volume;
    if (type == GROOVE_808)
        volume = edit_base(track, 0, volume);
    unsigned next_volume = adjust_value(volume, volume_steps, MIDI_MAX), cutoff = 0,
             next_cutoff = 0;
    if (cutoff_steps && type == GROOVE_303 && sources[track].bass) {
        cutoff =
            edit_base(track, BASS303_CUTOFF, bass303_bank_get(sources[track].bass, BASS303_CUTOFF));
        next_cutoff = adjust_value(cutoff, cutoff_steps, MIDI_MAX);
    }
    if (!program_steps && next_volume == volume && next_cutoff == cutoff) {
        fm1_web_resume();
        return;
    }
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_CONTROL + track);
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
    groove_lock_restore(track);
    /* Apply as MIDI messages, so the panel and MIDI share one path. */
    if (program_steps) {
        uint8_t m[2] = {
            (uint8_t)(MIDI_PROGRAM + groove_channel(track)),
            (uint8_t)(((int)tracks[track].program + program_steps % count + count) % count)};
        message(track, m, 2);
        if (type == GROOVE_DX7)
            groove_edit_track_reset(track);
    }
    if (next_volume != volume) {
        uint8_t m[3] = {(uint8_t)(MIDI_CONTROL + groove_channel(track)), CC_VOLUME,
                        (uint8_t)next_volume};
        message(track, m, 3);
    }
    if (next_cutoff != cutoff) {
        uint8_t m[3] = {(uint8_t)(MIDI_CONTROL + groove_channel(track)), CC_CUTOFF,
                        (uint8_t)next_cutoff};
        message(track, m, 3);
    }
    fm1_web_resume();
}

void groove_get_view(unsigned track, unsigned step, struct groove_view *view)
{
    if (!view || track >= GROOVE_TRACKS || step >= GROOVE_STEPS)
        return;
    uint32_t word = status[track].word;
    unsigned program_low = (word >> STATUS_PROGRAM_LOW) & 15U;
    unsigned program_high = (word >> STATUS_PROGRAM_HIGH) & 7U;
    view->program = (uint8_t)(program_low | program_high << 4);
    view->volume = (word >> STATUS_VOLUME) & 127U;
    view->level = (word >> STATUS_LEVEL) & 127U;
    view->ready = (word >> STATUS_READY) & 1U;
    view->modified = (word >> STATUS_MODIFIED) & 1U;
    view->type = (word >> STATUS_TYPE) & 7U;
    view->muted = (mute_mask >> track) & 1U;
    view->solo = (solo_mask >> track) & 1U;
    view->audible = tracks[track].audible;
    view->mono = tracks[track].controls.mono;
    groove_sequence_view(track, step, view);
}

__attribute__((cold, minsize)) void groove_mix_toggle(unsigned track, int solo)
{
    if (track >= GROOVE_TRACKS || track_roles[track] == GROOVE_TRACK_OFF)
        return;
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_MIX + track);
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
    fm1_web_pause();
    groove_lock_restore(track);
    /* Mute and solo exclude each other on one track. */
    if (solo) {
        solo_mask ^= 1U << track;
        if (solo_mask & (1U << track))
            mute_mask &= ~(1U << track);
    } else {
        mute_mask ^= 1U << track;
        if (mute_mask & (1U << track))
            solo_mask &= ~(1U << track);
    }
    session_mix_refresh();
    fm1_web_resume();
}

/* --- Tone parameters of the non-FM engines --- */

static unsigned drum_count(unsigned part)
{
    return (unsigned)drum808_nparams((int)part);
}

unsigned groove_tone_count(unsigned track, unsigned part)
{
    if (groove_source_type(track) == GROOVE_303)
        return part == 0 ? BASS303_NPARAMS : 0;
    if (groove_source_type(track) == GROOVE_PSG)
        return part == 0 ? PSG_PARAMS : 0;
    if (groove_source_type(track) == GROOVE_PLUCK)
        return part == 0 ? PLUCK_PARAMS : 0;
    if (groove_source_type(track) == GROOVE_SAMPLE)
        return part < SAMPLE_DRUM_PADS ? SAMPLE_DRUM_PARAMS : 0;
    if (groove_source_type(track) != GROOVE_808 || part > GROOVE_DRUMS)
        return 0;
    return drum_count(part);
}

const fm1_param_t *groove_tone_parameter(unsigned track, unsigned part, unsigned parameter)
{
    if (parameter >= groove_tone_count(track, part))
        return NULL;
    switch (groove_source_type(track)) {
    case GROOVE_303:
        return bass303_param((int)parameter);
    case GROOVE_PSG:
        return psg_param(parameter);
    case GROOVE_PLUCK:
        return pluck_param(parameter);
    case GROOVE_SAMPLE:
        return sampledrum_param(parameter);
    default:
        return drum808_param((int)part, (int)parameter);
    }
}

static FM1_DSP_CODE unsigned tone_value(unsigned track, unsigned part, unsigned parameter)
{
    switch (groove_source_type(track)) {
    case GROOVE_303:
        return bass303_bank_get(sources[track].bass, parameter);
    case GROOVE_PSG:
        return psg_get(sources[track].psg, parameter);
    case GROOVE_PLUCK:
        return pluck_get(sources[track].pluck, parameter);
    case GROOVE_SAMPLE:
        return sampledrum_get(sources[track].sample, part, parameter);
    default:
        return (unsigned)drum808_kit_get(sources[track].drums, (int)part, (int)parameter);
    }
}

__attribute__((cold, minsize)) int groove_tone_copy(unsigned track, unsigned part,
                                                    uint8_t values[GROOVE_TONE_PARAMS])
{
    unsigned count = groove_tone_count(track, part);
    if (!values || !count || count > GROOVE_TONE_PARAMS || !sources[track].ptr)
        return -1;
    if (edit_snapshot.track != track || edit_snapshot.part != part || status[track].edit_dirty) {
        fm1_web_pause();
        for (unsigned i = 0; i < count; ++i) {
            edit_snapshot.patch[i] = (uint8_t)tone_value(track, part, i);
            /* Show the saved value, not the one a sequencer lock plays now. */
            unsigned index =
                groove_source_type(track) == GROOVE_SAMPLE ? part * SAMPLE_DRUM_PARAMS + i : i;
            if (parameter_lock[track].active && parameter_lock[track].parameter == index &&
                groove_source_type(track) != GROOVE_808)
                edit_snapshot.patch[i] = parameter_lock[track].base;
        }
        memset(edit_snapshot.patch + count, 0, GROOVE_TONE_PARAMS - count);
        edit_snapshot.track = track;
        edit_snapshot.part = part;
        status[track].edit_dirty = 0;
        fm1_web_resume();
    }
    memcpy(values, edit_snapshot.patch, GROOVE_TONE_PARAMS);
    return (int)count;
}

__attribute__((cold, minsize)) void groove_tone_edit(unsigned track, unsigned part,
                                                     unsigned parameter, int delta)
{
    const fm1_param_t *p = groove_tone_parameter(track, part, parameter);
    if (!p || !delta || !sources[track].ptr)
        return;
    fm1_web_pause();
    unsigned old = tone_value(track, part, parameter);
    unsigned type = groove_source_type(track);
    if (type != GROOVE_808)
        old = edit_base(
            track, type == GROOVE_SAMPLE ? part * SAMPLE_DRUM_PARAMS + parameter : parameter, old);
    unsigned value = adjust_value(old, delta, p->max);
    if (value != old) {
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_edit_checkpoint(UNDO_TONE + track * 256U + part * GROOVE_TONE_PARAMS +
                                   parameter);
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_project_touch();
        groove_lock_restore(track);
        if (groove_source_type(track) == GROOVE_303)
            bass_parameter(track, parameter, value);
        else if (groove_source_type(track) == GROOVE_PSG ||
                 groove_source_type(track) == GROOVE_PLUCK)
            simple_parameter(track, parameter, value);
        else {
            if (groove_source_type(track) == GROOVE_SAMPLE)
                sampledrum_set(sources[track].sample, part, parameter, value);
            else {
                drum808_kit_set(sources[track].drums, (int)part, (int)parameter, (int)value);
                stereo_refresh();
            }
            tracks[track].modified = 1;
            status[track].edit_dirty = 1;
        }
        publish(track, 0);
    }
    fm1_web_resume();
}

/* --- FM patches and the track envelope or LFO --- */

__attribute__((cold, minsize)) int groove_fm_copy(unsigned track, uint8_t patch[PATCH_BYTES],
                                                  struct groove_fm_controls *controls)
{
    if (groove_source_type(track) != GROOVE_DX7 || !patch)
        return -1;
    if (track_roles[track] == GROOVE_TRACK_OFF) {
        memcpy(patch, dormant[track]->preset.data, PATCH_BYTES);
        if (controls)
            *controls = dormant[track]->preset.controls;
        return 0;
    }
    if (edit_snapshot.track != track || status[track].edit_dirty) {
        fm1_web_pause();
        memcpy(edit_snapshot.patch, sources[track].patch, sizeof edit_snapshot.patch);
        if (parameter_lock[track].active)
            edit_snapshot.patch[parameter_lock[track].parameter] = parameter_lock[track].base;
        edit_snapshot.controls = tracks[track].controls;
        edit_snapshot.track = track;
        status[track].edit_dirty = 0;
        fm1_web_resume();
    }
    /* A MIDI program change after the dirty check may leave this frame on
     * the prior complete snapshot. Its dirty flag refreshes the next frame. */
    memcpy(patch, edit_snapshot.patch, sizeof edit_snapshot.patch);
    if (controls)
        *controls = edit_snapshot.controls;
    return 0;
}

/* Largest value of each patch byte, in the order of the names listed in
 * groove_lock_parameter_name(). */
static FM1_DSP_CODE unsigned fm_limit(unsigned parameter)
{
    static FM1_DSP_DATA const uint8_t op_max[OP_BYTES] = {
        99, 99, 99, 99, 99, 99, 99, 99, /* envelope rates and levels */
        99, 99, 99, 3,  3,              /* level scaling: breakpoint, depths, curves */
        7,  3,  7,  99,                 /* rate scale, AM, velocity, output */
        1,  31, 99, 14                  /* mode, coarse, fine, detune */
    };
    static FM1_DSP_DATA const uint8_t global_max[PATCH_NAME - PATCH_PITCH_ENV] = {
        99, 99, 99, 99, 99, 99, 99, 99, /* pitch envelope */
        31, 7,  1,                      /* algorithm, feedback, oscillator sync */
        99, 99, 99, 99, 1,  5,          /* LFO speed, delay, depths, sync, wave */
        7,  48                          /* pitch sensitivity, transpose */
    };
    if (parameter < PATCH_PITCH_ENV)
        return op_max[parameter % OP_BYTES];
    if (parameter < PATCH_NAME)
        return global_max[parameter - PATCH_PITCH_ENV];
    return parameter == PATCH_OPERATORS ? ALL_OPERATORS : 127;
}

/* --- Parameter locks --- */

unsigned groove_lock_parameter_count(unsigned track)
{
    unsigned type = groove_source_type(track);
    return type == GROOVE_DX7      ? PATCH_NAME
           : type == GROOVE_303    ? BASS303_NPARAMS
           : type == GROOVE_SAMPLE ? SAMPLE_DRUM_PADS * SAMPLE_DRUM_PARAMS
           : type == GROOVE_808    ? 1
           : type < GROOVE_SOURCES ? SIMPLE_PARAMS
                                   : 0;
}

__attribute__((cold, minsize)) const char *groove_lock_parameter_name(unsigned track,
                                                                      unsigned parameter)
{
    /* Control-thread scratch: consumed immediately by the panel renderer. */
    static char name[32];
    unsigned type = groove_source_type(track);
    if (parameter >= groove_lock_parameter_count(track))
        return "NONE";
    if (type == GROOVE_DX7) {
        static const char *const op[] = {
            "RATE 1",      "RATE 2",     "RATE 3",     "RATE 4",     "LEVEL 1",     "LEVEL 2",
            "LEVEL 3",     "LEVEL 4",    "BREAKPOINT", "LEFT DEPTH", "RIGHT DEPTH", "LEFT CURVE",
            "RIGHT CURVE", "RATE SCALE", "AM SENS",    "VELOCITY",   "OUTPUT",      "OSC MODE",
            "COARSE",      "FINE",       "DETUNE"};
        static const char *const global[] = {
            "PITCH RATE 1",  "PITCH RATE 2",  "PITCH RATE 3",  "PITCH RATE 4",    "PITCH LEVEL 1",
            "PITCH LEVEL 2", "PITCH LEVEL 3", "PITCH LEVEL 4", "ALGORITHM",       "FEEDBACK",
            "OSC SYNC",      "LFO SPEED",     "LFO DELAY",     "LFO PITCH DEPTH", "LFO AM DEPTH",
            "LFO SYNC",      "LFO WAVE",      "PITCH SENS",    "TRANSPOSE"};
        if (parameter >= PATCH_PITCH_ENV)
            return global[parameter - PATCH_PITCH_ENV];
        /* "OP6 " plus the name; patches store operator 6 first. */
        memcpy(name, "OP6 ", 4);
        name[2] = (char)('6' - parameter / OP_BYTES);
        strcpy(name + 4, op[parameter % OP_BYTES]);
        return name;
    }
    if (type == GROOVE_808)
        return "VOLUME";
    const fm1_param_t *p =
        groove_tone_parameter(track, type == GROOVE_SAMPLE ? parameter / SAMPLE_DRUM_PARAMS : 0,
                              type == GROOVE_SAMPLE ? parameter % SAMPLE_DRUM_PARAMS : parameter);
    if (p && type == GROOVE_SAMPLE) {
        unsigned pad = parameter / SAMPLE_DRUM_PARAMS + 1;
        /* "PAD00 " with the pad number filled in. */
        memcpy(name, "PAD00 ", 7);
        name[3] = (char)('0' + pad / 10);
        name[4] = (char)('0' + pad % 10);
        strncat(name, p->name, sizeof name - 7);
        return name;
    }
    return p ? p->name : "NONE";
}

/* Write a parameter without marking the sound as edited. */
static FM1_DSP_CODE void lock_value(unsigned track, unsigned parameter, unsigned value)
{
    switch (groove_source_type(track)) {
    case GROOVE_DX7:
        sources[track].patch[parameter] = (uint8_t)value;
        break;
    case GROOVE_303:
        bass303_bank_set(sources[track].bass, parameter, value);
        break;
    case GROOVE_PSG:
        psg_set(sources[track].psg, parameter, value);
        break;
    case GROOVE_PLUCK:
        pluck_set(sources[track].pluck, parameter, value);
        break;
    case GROOVE_SAMPLE:
        sampledrum_set(sources[track].sample, parameter / SAMPLE_DRUM_PARAMS,
                       parameter % SAMPLE_DRUM_PARAMS, value);
        break;
    case GROOVE_808:
        tracks[track].volume = (uint8_t)value;
        break;
    }
}

FM1_DSP_CODE void groove_lock_restore(unsigned track)
{
    if (!parameter_lock[track].active)
        return;
    lock_value(track, parameter_lock[track].parameter, parameter_lock[track].base);
    parameter_lock[track].active = 0;
}

FM1_DSP_CODE void groove_lock_apply(unsigned track, unsigned parameter, unsigned value)
{
    if (track >= GROOVE_TRACKS || !sources[track].ptr ||
        parameter >= groove_lock_parameter_count(track))
        return;
    groove_lock_restore(track);
    unsigned type = groove_source_type(track), base, limit;
    if (type == GROOVE_DX7) {
        base = sources[track].patch[parameter];
        limit = fm_limit(parameter);
    } else if (type == GROOVE_808) {
        base = tracks[track].volume;
        limit = MIDI_MAX;
    } else {
        unsigned part = type == GROOVE_SAMPLE ? parameter / SAMPLE_DRUM_PARAMS : 0;
        unsigned index = type == GROOVE_SAMPLE ? parameter % SAMPLE_DRUM_PARAMS : parameter;
        base = tone_value(track, part, index);
        limit = groove_tone_parameter(track, part, index)->max;
    }
    parameter_lock[track].parameter = (uint8_t)parameter;
    parameter_lock[track].base = (uint8_t)base;
    parameter_lock[track].active = 1;
    /* Locks store 0..127; scale to the parameter's own range, rounded. */
    lock_value(track, parameter, (value * limit + 63U) / 127U);
}

__attribute__((cold, minsize)) int groove_fm_import(unsigned track,
                                                    const uint8_t patch[PATCH_BYTES])
{
    if (!patch || groove_source_type(track) != GROOVE_DX7 || !sources[track].ptr)
        return GROOVE_PROJECT_INVALID;
    for (unsigned i = 0; i < PATCH_BYTES; ++i)
        if (patch[i] > fm_limit(i))
            return GROOVE_PROJECT_INVALID;
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_FM_IMPORT + track);
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
    fm1_web_pause();
    groove_lock_restore(track);
    control_panic(track);
    memcpy(sources[track].patch, patch, PATCH_BYTES);
    memset(&tracks[track].controls, 0, sizeof tracks[track].controls);
    tracks[track].controls.envelope[ADSR_SUSTAIN] = ENVELOPE_MAX;
    /* Bit i of controls.operators mutes OP(i+1); the patch mask lists OP6 first. */
    for (unsigned i = 0; i < FM_OPERATORS; ++i)
        if (!(patch[PATCH_OPERATORS] & (1U << (FM_OPERATORS - 1U - i))))
            tracks[track].controls.operators |= (uint8_t)(1U << i);
    synth_dx7_set_operator_mask(sources[track].fm, patch[PATCH_OPERATORS]);
    synth_dx7_set_poly_mode(sources[track].fm, 0);
    synth_dx7_set_adsr(sources[track].fm, 0, 0, 0, ENVELOPE_MAX, 0);
    synth_dx7_lfo_reset(sources[track].fm, sources[track].patch);
    tracks[track].modified = 1;
    status[track].edit_dirty = 1;
    publish(track, 0);
    fm1_web_resume();
    return 0;
}

__attribute__((cold, minsize)) void groove_fm_name_edit(unsigned track, unsigned character,
                                                        char value)
{
    if (groove_source_type(track) != GROOVE_DX7 || !sources[track].ptr ||
        character >= PATCH_NAME_LENGTH || value < PRINTABLE_FIRST || value > PRINTABLE_LAST)
        return;
    fm1_web_pause();
    if (sources[track].patch[PATCH_NAME + character] != (uint8_t)value) {
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_edit_checkpoint(UNDO_FM_NAME + track);
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_project_touch();
        groove_lock_restore(track);
        sources[track].patch[PATCH_NAME + character] = (uint8_t)value;
        tracks[track].modified = 1;
        status[track].edit_dirty = 1;
        publish(track, 0);
    }
    fm1_web_resume();
}

__attribute__((cold, minsize)) void groove_fm_edit(unsigned track, unsigned parameter, int delta)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    if (groove_source_type(track) != GROOVE_DX7 || parameter >= PATCH_NAME || !delta)
        return;
    unsigned limit = fm_limit(parameter);
    fm1_web_pause();
    unsigned old = edit_base(track, parameter, sources[track].patch[parameter]);
    unsigned value = adjust_value(old, delta, limit);
    if (value != old) {
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_edit_checkpoint(UNDO_FM + track * 256U + parameter);
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_project_touch();
        groove_lock_restore(track);
        sources[track].patch[parameter] = (uint8_t)value;
        status[track].edit_dirty = 1;
        tracks[track].modified = 1;
        /* Match the original LFO page: depths do not restart the LFO. */
        if ((parameter == PATCH_LFO_SPEED || parameter == PATCH_LFO_DELAY ||
             parameter == PATCH_LFO_SYNC || parameter == PATCH_LFO_WAVE) &&
            sources[track].fm)
            synth_dx7_lfo_reset(sources[track].fm, sources[track].patch);
        publish(track, 0);
    }
    fm1_web_resume();
}

__attribute__((cold, minsize)) void groove_lfo_edit(unsigned track, unsigned parameter, int delta)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    if (track >= GROOVE_TRACKS || groove_source_type(track) == GROOVE_DX7 ||
        parameter >= LFO_SETTINGS || !delta)
        return;
    uint8_t values[LFO_SETTINGS];
    groove_lfo_copy(track, values);
    unsigned limit = parameter < LFO_TARGET    ? ENVELOPE_MAX
                     : parameter == LFO_TARGET ? LFO_PAN
                                               : LFO_SAW_DOWN;
    unsigned value = adjust_value(values[parameter], delta, limit);
    if (value == values[parameter])
        return;
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_LFO + track * 4U + parameter);
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
    fm1_web_pause();
    values[parameter] = (uint8_t)value;
    memcpy(tracks[track].controls.envelope, values, LFO_SETTINGS);
    tracks[track].controls.enabled = 1;
    /* Rate edits retain phase, and changing depth never retriggers a note. */
    modulation[track].increment =
        (uint32_t)((UINT64_C(4294967296) * FM1_BLOCK_FRAMES * groove_lfo_rate(values[LFO_RATE])) /
                   (FM1_SAMPLE_RATE * 100U));
    tracks[track].modified = 1;
    stereo_refresh();
    publish(track, 0);
    fm1_web_resume();
}

static void adsr_apply(unsigned track)
{
    const struct groove_fm_controls *c = &tracks[track].controls;
    if (sources[track].fm)
        synth_dx7_set_adsr(sources[track].fm, c->enabled, c->envelope[ADSR_ATTACK],
                           c->envelope[ADSR_DECAY], c->envelope[ADSR_SUSTAIN],
                           c->envelope[ADSR_RELEASE]);
    tracks[track].modified = 1;
    status[track].edit_dirty = 1;
    publish(track, 0);
}

__attribute__((cold, minsize)) void groove_adsr_edit(unsigned track, unsigned parameter, int delta)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    if (groove_source_type(track) != GROOVE_DX7 || parameter >= ADSR_SETTINGS || !delta)
        return;
    fm1_web_pause();
    unsigned value = adjust_value(tracks[track].controls.envelope[parameter], delta, ENVELOPE_MAX);
    if (value != tracks[track].controls.envelope[parameter] || !tracks[track].controls.enabled) {
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_edit_checkpoint(UNDO_ADSR + track * 4U + parameter);
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_project_touch();
        groove_lock_restore(track);
        tracks[track].controls.envelope[parameter] = (uint8_t)value;
        /* Turning an envelope control is enough to hear it. Browsing ENV
         * leaves the original DX7 envelope intact; PRESETS can bypass it. */
        tracks[track].controls.enabled = 1;
        adsr_apply(track);
    }
    fm1_web_resume();
}

__attribute__((cold, minsize)) void groove_adsr_enable(unsigned track, int enabled)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    if (groove_source_type(track) != GROOVE_DX7)
        return;
    fm1_web_pause();
    if (tracks[track].controls.enabled != (enabled != 0)) {
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_edit_checkpoint(UNDO_ADSR_ENABLE + track);
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_project_touch();
        groove_lock_restore(track);
        tracks[track].controls.enabled = enabled != 0;
        adsr_apply(track);
    }
    fm1_web_resume();
}

__attribute__((cold, minsize)) void groove_operator_toggle(unsigned track, unsigned op)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    if (groove_source_type(track) != GROOVE_DX7 || op >= FM_OPERATORS)
        return;
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_OPERATOR + track);
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_project_touch();
    fm1_web_pause();
    groove_lock_restore(track);
    unsigned muted = tracks[track].controls.operators ^= (uint8_t)(1U << op), mask = 0;
    /* UI OP1..OP6 is the reverse of the engine's VCED storage order. */
    for (unsigned i = 0; i < FM_OPERATORS; ++i)
        if (!(muted & (1U << i)))
            mask |= 1U << (FM_OPERATORS - 1U - i);
    sources[track].patch[PATCH_OPERATORS] = (uint8_t)mask;
    if (sources[track].fm)
        synth_dx7_set_operator_mask(sources[track].fm, (uint8_t)mask);
    tracks[track].modified = 1;
    status[track].edit_dirty = 1;
    publish(track, 0);
    fm1_web_resume();
}

__attribute__((cold, minsize)) void groove_mono_set(unsigned track, unsigned mono)
{
    if (groove_track_role(track) == GROOVE_TRACK_OFF)
        return;
    unsigned type = groove_source_type(track);
    if (type != GROOVE_DX7 && type != GROOVE_303)
        return;
    fm1_web_pause();
    if (tracks[track].controls.mono != (mono != 0)) {
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_edit_checkpoint(UNDO_MONO + track);
        if (track_roles[track] == GROOVE_TRACK_NORMAL)
            groove_project_touch();
        groove_lock_restore(track);
        tracks[track].controls.mono = mono != 0;
        if (type == GROOVE_303)
            control_panic(track);
        else if (sources[track].fm)
            synth_dx7_set_poly_mode(sources[track].fm, (uint8_t)(mono != 0));
        tracks[track].modified = 1;
        status[track].edit_dirty = 1;
        publish(track, 0);
    }
    fm1_web_resume();
}

/* --- Drum pads and keys --- */

/* General MIDI note of each 808 part. */
static FM1_DSP_DATA const uint8_t drum_notes[GROOVE_DRUMS] = {
    [D8_BD] = 36, [D8_SD] = 38, [D8_LT] = 41, [D8_MT] = 45, [D8_HT] = 48, [D8_RS] = 37,
    [D8_CP] = 39, [D8_CB] = 56, [D8_CY] = 49, [D8_OH] = 46, [D8_CH] = 42,
};

FM1_DSP_CODE unsigned groove_drum_note(unsigned drum)
{
    return drum_notes[drum % GROOVE_DRUMS];
}

FM1_DSP_CODE int groove_drum_index(unsigned note)
{
    for (unsigned i = 0; i < GROOVE_DRUMS; ++i)
        if (drum_notes[i] == note)
            return (int)i;
    /* Similar General MIDI drums play the closest part. */
    switch (note) {
    case 35: /* acoustic bass drum */
        return D8_BD;
    case 40: /* electric snare */
        return D8_SD;
    case 43: /* high floor tom */
        return D8_LT;
    case 47: /* low-mid tom */
        return D8_MT;
    case 50: /* high tom */
        return D8_HT;
    case 51: /* ride cymbal */
        return D8_CY;
    case 44: /* pedal hi-hat */
        return D8_CH;
    default:
        return -1;
    }
}

unsigned groove_key_note(unsigned track, unsigned key, int octave)
{
    if (groove_source_type(track) == GROOVE_SAMPLE) {
        /* The white keys from the lowest one play the eight pads. */
        static const uint8_t keys[SAMPLE_DRUM_PADS] = {0, 2, 4, 6, 7, 9, 11, 12};
        for (unsigned i = 0; i < SAMPLE_DRUM_PADS; ++i)
            if (key == keys[i])
                return sampledrum_note(i);
        return NO_PAD_NOTE;
    }
    if (groove_source_type(track) == GROOVE_808)
        return groove_drum_note(key);
    int note = 53 + (int)key + octave * 12; /* the lowest key is F */
    return (unsigned)(note < 0 ? 0 : note > MIDI_MAX ? MIDI_MAX : note);
}

FM1_DSP_CODE unsigned groove_pad_count(unsigned track)
{
    unsigned type = groove_source_type(track);
    return type == GROOVE_808 ? GROOVE_DRUMS : type == GROOVE_SAMPLE ? SAMPLE_DRUM_PADS : 0;
}

FM1_DSP_CODE unsigned groove_pad_note(unsigned track, unsigned pad)
{
    if (pad >= groove_pad_count(track))
        return NO_PAD_NOTE;
    return groove_source_type(track) == GROOVE_SAMPLE ? sampledrum_note(pad)
                                                      : groove_drum_note(pad);
}

FM1_DSP_CODE int groove_pad_index(unsigned track, unsigned note)
{
    unsigned type = groove_source_type(track);
    return type == GROOVE_SAMPLE ? sampledrum_index(note)
           : type == GROOVE_808  ? groove_drum_index(note)
                                 : -1;
}

const char *groove_pad_name(unsigned track, unsigned pad)
{
    static const char *const names[GROOVE_DRUMS] = {"KICK",     "SNARE",    "LOW TOM",   "MID TOM",
                                                    "HIGH TOM", "RIM",      "CLAP",      "COWBELL",
                                                    "CYMBAL",   "OPEN HAT", "CLOSED HAT"};
    return groove_source_type(track) == GROOVE_SAMPLE ? sampledrum_name(pad)
           : pad < GROOVE_DRUMS                       ? names[pad]
                                                      : "KIT SETTINGS";
}

const char *groove_pad_label(unsigned track, unsigned pad)
{
    static const char *const labels[GROOVE_DRUMS + 1] = {"BD",   "SD",  "LT",  "MT", "HT", "RIM",
                                                         "CLAP", "COW", "CYM", "OH", "CH", "KIT"};
    return groove_source_type(track) == GROOVE_SAMPLE ? sampledrum_label(pad)
           : pad <= GROOVE_DRUMS                      ? labels[pad]
                                                      : "";
}

/* --- Presets and projects --- */

static const fm1_param_t *preset_parameter(unsigned type, unsigned index)
{
    return type == GROOVE_303   ? bass303_param((int)index)
           : type == GROOVE_PSG ? psg_param(index)
                                : pluck_param(index);
}

/* Check every value before use: projects also come from Flash and imports. */
__attribute__((cold, minsize)) int groove_project_valid(const struct groove_project *p)
{
    if (!p || p->tempo < 30 || p->tempo > 300 || !groove_sequence_valid(p))
        return 0;
    for (unsigned i = 0; i < sizeof p->name; ++i)
        if (p->name[i] < PRINTABLE_FIRST || p->name[i] > PRINTABLE_LAST)
            return 0;
    for (unsigned i = 0; i < sizeof p->effects; ++i)
        if (p->effects[i] > (i == FX_DELAY_TIME ? GROOVE_DELAY_FREE_LAST : 127))
            return 0;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        const struct groove_preset *preset = &p->preset[t];
        const struct groove_fm_controls *controls = &preset->controls;
        unsigned type = preset->type;
        if ((p->arp[t][1] & ARP_SWING_MASK) > ARP_SWING_MAX || type >= GROOVE_SOURCES ||
            preset->volume > MIDI_MAX || preset->modified > 1 || controls->enabled > 1 ||
            preset->sequence_pages > 3 ||
            preset->sampler_pads != (type == GROOVE_SAMPLE ? SAMPLE_DRUM_PADS : 0) ||
            controls->operators > ALL_OPERATORS || controls->mono > 1 ||
            preset->program >= (type == GROOVE_DX7   ? FM1_FM_PROGRAMS
                                : type == GROOVE_303 ? BASS303_WAVES
                                : type == GROOVE_PSG ? PSG_MODES
                                                     : 1))
            return 0;
        for (unsigned i = 0; i < ADSR_SETTINGS; ++i)
            if (controls->envelope[i] > ENVELOPE_MAX)
                return 0;
        if (type != GROOVE_DX7 && controls->enabled &&
            (controls->envelope[LFO_TARGET] > LFO_PAN ||
             controls->envelope[LFO_WAVE] > LFO_SAW_DOWN))
            return 0;
        if (type == GROOVE_DX7) {
            for (unsigned i = 0; i < PATCH_BYTES; ++i)
                if (preset->data[i] > fm_limit(i))
                    return 0;
        } else if (type == GROOVE_808) {
            if (!drum808_preset_valid(preset->data))
                return 0;
        } else if (type == GROOVE_SAMPLE) {
            for (unsigned pad = 0; pad < SAMPLE_DRUM_PADS; ++pad)
                for (unsigned i = 0; i < SAMPLE_DRUM_PARAMS; ++i)
                    if (preset->data[pad * SAMPLE_DRUM_PARAMS + i] > sampledrum_param(i)->max)
                        return 0;
        } else {
            unsigned count = type == GROOVE_303 ? BASS303_NPARAMS : SIMPLE_PARAMS;
            for (unsigned i = 0; i < count; ++i)
                if (preset->data[i] > preset_parameter(type, i)->max)
                    return 0;
            /* 303 and PSG keep their program in a parameter too; both must agree. */
            if ((type == GROOVE_303 && preset->program != preset->data[BASS303_WAVE]) ||
                (type == GROOVE_PSG && preset->program != preset->data[PSG_MODE]))
                return 0;
        }
    }
    return 1;
}

__attribute__((cold, minsize)) int groove_project_capture(struct groove_project *p)
{
    if (!p)
        return GROOVE_PROJECT_INVALID;
    fm1_web_pause();
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (!sources[t].ptr && track_roles[t] != GROOVE_TRACK_OFF) {
            fm1_web_resume();
            return GROOVE_PROJECT_MEMORY;
        }
    memset(p, 0, sizeof *p);
    groove_sequence_copy(p);
    p->mute = (uint8_t)mute_mask;
    p->solo = (uint8_t)solo_mask;
    char name[13];
    groove_project_name(name);
    memcpy(p->name, name, sizeof p->name);
    groove_effects_get(p->effects);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        struct groove_preset *preset = &p->preset[t];
        /* An Off track has no engine: save the row that was set aside for it. */
        if (track_roles[t] == GROOVE_TRACK_OFF) {
            uint8_t pages = preset->sequence_pages;
            *preset = dormant[t]->preset;
            preset->sequence_pages = pages;
            memcpy(p->arp[t], dormant[t]->arp, 2);
            continue;
        }
        preset->type = tracks[t].type;
        preset->program = tracks[t].program;
        preset->volume = tracks[t].volume;
        preset->modified = tracks[t].modified;
        preset->controls = tracks[t].controls;
        if (preset->type == GROOVE_DX7)
            memcpy(preset->data, sources[t].patch, sizeof sources[t].patch);
        else if (preset->type == GROOVE_808) {
            drum808_kit_store(sources[t].drums, preset->data);
        } else if (preset->type == GROOVE_SAMPLE) {
            preset->sampler_pads = SAMPLE_DRUM_PADS;
            for (unsigned pad = 0; pad < SAMPLE_DRUM_PADS; ++pad)
                for (unsigned i = 0; i < SAMPLE_DRUM_PARAMS; ++i)
                    preset->data[pad * SAMPLE_DRUM_PARAMS + i] =
                        (uint8_t)sampledrum_get(sources[t].sample, pad, i);
        } else {
            unsigned count = preset->type == GROOVE_303 ? BASS303_NPARAMS : SIMPLE_PARAMS;
            for (unsigned i = 0; i < count; ++i)
                preset->data[i] = (uint8_t)tone_value(t, 0, i);
        }
        /* Save the edited value, not the one a sequencer lock plays now. */
        if (parameter_lock[t].active) {
            unsigned index = parameter_lock[t].parameter;
            if (preset->type == GROOVE_808)
                preset->volume = parameter_lock[t].base;
            else
                preset->data[index] = parameter_lock[t].base;
        }
        /* A Play track ignores the arrangement, so its row carries no pattern. */
        if (track_roles[t] == GROOVE_TRACK_PLAY) {
            memset(p->step[t], 0, sizeof p->step[t]);
            if (!groove_pad_count(t))
                for (unsigned step = 0; step < GROOVE_STEPS; ++step)
                    p->step[t][step].note = DEFAULT_NOTE;
            for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
                if (p->sequence.lock[i].track == t)
                    p->sequence.lock[i].track = LOCK_UNUSED;
        }
        preset->data[PRESET_SENDS] =
            tracks[t].sends[SEND_REVERB] | (tracks[t].sends[SEND_DELAY] << 4);
        /* Packed as documented at groove_project.arp. */
        p->arp[t][0] = arpeggio[t].rate | (arpeggio[t].mode << 2) | (arpeggio[t].octaves << 4) |
                       (arpeggio[t].gate << 6);
        p->arp[t][1] = arpeggio[t].swing | (arpeggio[t].hold << 6) | (arpeggio[t].enabled << 7);
    }
    fm1_web_resume();
    return 0;
}

/* Load a validated preset into an engine that is freshly created or reset. */
static __attribute__((cold, minsize)) void preset_apply(struct source *s,
                                                        const struct groove_preset *p)
{
    if (p->type == GROOVE_DX7) {
        const struct groove_fm_controls *controls = &p->controls;
        memcpy(s->patch, p->data, sizeof s->patch);
        /* controls.operators holds muted UI operators; the engine wants sounding ones. */
        unsigned mask = 0;
        for (unsigned i = 0; i < FM_OPERATORS; ++i)
            if (!(controls->operators & (1U << i)))
                mask |= 1U << (FM_OPERATORS - 1U - i);
        synth_dx7_set_operator_mask(s->fm, (uint8_t)mask);
        s->patch[PATCH_OPERATORS] = (uint8_t)mask;
        synth_dx7_set_poly_mode(s->fm, controls->mono);
        synth_dx7_set_adsr(s->fm, controls->enabled, controls->envelope[ADSR_ATTACK],
                           controls->envelope[ADSR_DECAY], controls->envelope[ADSR_SUSTAIN],
                           controls->envelope[ADSR_RELEASE]);
        synth_dx7_lfo_reset(s->fm, s->patch);
    } else if (p->type == GROOVE_808) {
        (void)drum808_kit_load(s->drums, p->data);
    } else if (p->type == GROOVE_SAMPLE) {
        for (unsigned pad = 0; pad < SAMPLE_DRUM_PADS; ++pad)
            for (unsigned i = 0; i < SAMPLE_DRUM_PARAMS; ++i)
                sampledrum_set(s->sample, pad, i, p->data[pad * SAMPLE_DRUM_PARAMS + i]);
    } else {
        unsigned count = p->type == GROOVE_303 ? BASS303_NPARAMS : SIMPLE_PARAMS;
        for (unsigned i = 0; i < count; ++i) {
            if (p->type == GROOVE_303)
                bass303_bank_set(s->bass, i, p->data[i]);
            else if (p->type == GROOVE_PSG)
                psg_set(s->psg, i, p->data[i]);
            else
                pluck_set(s->pluck, i, p->data[i]);
        }
        if (p->type == GROOVE_303)
            bass303_bank_panic(s->bass);
    }
}

static __attribute__((cold, minsize)) void track_preset_apply(unsigned t,
                                                              const struct groove_preset *preset)
{
    preset_apply(&sources[t], preset);
    tracks[t].type = preset->type;
    tracks[t].program = preset->program;
    tracks[t].volume = tracks[t].gain_volume = preset->volume;
    tracks[t].modified = preset->modified;
    tracks[t].controls = preset->controls;
    tracks[t].sends[SEND_REVERB] = preset->data[PRESET_SENDS] & 15U;
    tracks[t].sends[SEND_DELAY] = preset->data[PRESET_SENDS] >> 4;
    lfo_reset(t);
    tracks[t].gain = source_gain(preset->type, preset->volume);
    tracks[t].audible = track_audible(t);
    status[t].edit_dirty = 1;
    publish(t, 0);
}

#define SESSION_PAUSE fm1_web_pause
#define SESSION_RESUME fm1_web_resume
#include "track_session.inc"

/* A track import must leave other voices, modulation, effects and clocks running. */
__attribute__((cold, minsize)) int groove_timbre_apply(unsigned track,
                                                       const struct groove_project *p)
{
    if (track >= GROOVE_TRACKS || track_roles[track] == GROOVE_TRACK_OFF ||
        !groove_project_valid(p))
        return GROOVE_PROJECT_INVALID;
    const struct groove_preset *preset = &p->preset[track];
    struct source next;
    unsigned reuse = sources[track].ptr && tracks[track].type == preset->type;
    fm1_web_pause();
    if (!reuse && source_create(&next, preset->type, preset->program)) {
        fm1_web_resume();
        return GROOVE_PROJECT_MEMORY;
    }
    if (track_roles[track] == GROOVE_TRACK_NORMAL)
        groove_edit_checkpoint(UNDO_TIMBRE + track);
    control_panic(track);
    if (reuse)
        source_reset(&sources[track], preset->type);
    else {
        source_destroy(track);
        sources[track] = next;
    }
    track_preset_apply(track, preset);
    if (track_roles[track] == GROOVE_TRACK_NORMAL) {
        groove_sequence_replace(track, 0, p->step[track], GROOVE_STEPS);
        groove_sequence_options_set(&p->sequence);
    }
    groove_sequence_source_changed(track);
    stereo_refresh();
    edit_snapshot.track = ~0U;
    fm1_web_resume();
    return 0;
}

/* Restore runs only on the control path; keep its allocation plan compact. */
__attribute__((cold, minsize)) static int project_apply(const struct groove_project *p,
                                                        unsigned operation)
{
    if (!groove_project_valid(p))
        return GROOVE_PROJECT_INVALID;

    /* Patches come from the project, so stage only allocation handles. */
    struct {
        void *ptr, *allocation;
    } next[GROOVE_TRACKS];
    struct source created;
    /* Track masks. used: its old engine stays in service, here or on another
     * track. reused: already served by an old engine. Play and Off tracks start
     * in both, so nothing below replaces or frees their engines. */
    unsigned used = track_group(GROOVE_TRACK_PLAY) | track_group(GROOVE_TRACK_OFF), reused = used;
    unsigned normal = track_group(GROOVE_TRACK_NORMAL);
    fm1_web_pause();
    /* Reserve matching tracks first, then reuse other instances of the same
     * type. Until every missing instance is allocated, all old state stays
     * untouched. Reloading/reordering the same types needs no heap allocation. */
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        if ((normal & (1U << t)) && sources[t].ptr && tracks[t].type == p->preset[t].type) {
            next[t].ptr = sources[t].ptr;
            next[t].allocation = sources[t].allocation;
            used |= 1U << t;
            reused |= 1U << t;
        }
    }
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        if (reused & (1U << t))
            continue;
        for (unsigned old = 0; old < GROOVE_TRACKS; ++old) {
            if (!(used & (1U << old)) && sources[old].ptr &&
                tracks[old].type == p->preset[t].type) {
                next[t].ptr = sources[old].ptr;
                next[t].allocation = sources[old].allocation;
                used |= 1U << old;
                reused |= 1U << t;
                break;
            }
        }
        if (!(reused & (1U << t))) {
            if (source_create(&created, p->preset[t].type, p->preset[t].program)) {
                /* Out of memory: free only what this call created. */
                for (unsigned i = 0; i < t; ++i)
                    if (!(reused & (1U << i)))
                        source_dispose(next[i].ptr, next[i].allocation, p->preset[i].type);
                fm1_web_resume();
                return GROOVE_PROJECT_MEMORY;
            }
            next[t].ptr = created.ptr;
            next[t].allocation = created.allocation;
        }
    }
    /* No fallible operations remain. Retire unused instances, reset retained
     * ones to fresh-engine defaults, then publish all tracks before resuming. */
    if (operation)
        groove_edit_checkpoint(operation);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (!(used & (1U << t)))
            source_destroy(t);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (normal & (1U << t)) {
            groove_midi_track_reset(t);
            alt_hold[t] = 0;
            memset(live[t], 0, sizeof live[t]);
            memset(&seq_note[t], 0, sizeof seq_note[t]);
            memset(&parameter_lock[t], 0, sizeof parameter_lock[t]);
            session_arp_apply(t, p->arp[t]);
        }
    /* Older projects could save both flags. Solo wins on import. */
    mute_mask = (mute_mask & ~normal) | (p->mute & ~p->solo & normal);
    solo_mask = (solo_mask & ~normal) | (p->solo & normal);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        const struct groove_preset *preset = &p->preset[t];
        if (!(normal & (1U << t))) {
            session_project_row(t, p);
            if (track_roles[t] == GROOVE_TRACK_OFF) {
                tracks[t].type = preset->type;
                tracks[t].program = preset->program;
                tracks[t].volume = preset->volume;
                tracks[t].controls = preset->controls;
                tracks[t].modified = preset->modified;
                tracks[t].audible = 0;
                publish(t, 0);
            }
            continue;
        }
        sources[t].ptr = next[t].ptr;
        sources[t].allocation = next[t].allocation;
        if (reused & (1U << t))
            source_reset(&sources[t], preset->type);
        track_preset_apply(t, preset);
        /* Unpack the two bytes described at groove_project.arp. */
        unsigned notes = p->arp[t][0], behavior = p->arp[t][1];
        arpeggio[t].rate = notes & 3U;
        arpeggio[t].mode = (notes >> 2) & 3U;
        arpeggio[t].octaves = (notes >> 4) & 3U;
        arpeggio[t].gate = notes >> 6;
        arpeggio[t].swing = behavior & ARP_SWING_MASK;
        arpeggio[t].hold = (behavior >> 6) & 1U;
        arpeggio[t].enabled = behavior >> 7;
    }
    audio_reset();
    groove_sequence_restore(p);
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (normal & (1U << t))
            groove_edit_track_reset(t);
    groove_effects_restore(p->effects);
    stereo_refresh();
    groove_project_metadata(p);
    edit_snapshot.track = ~0U;
    fm1_web_resume();
    return 0;
}

int groove_project_apply(const struct groove_project *p)
{
    return project_apply(p, 0);
}

int groove_project_apply_edit(const struct groove_project *p, unsigned operation)
{
    return project_apply(p, operation);
}
