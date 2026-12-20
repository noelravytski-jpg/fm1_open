/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Browser reverb and delay. */
#include "mixer.h"
#include "fixed.h"
#include <string.h>

enum {
    COMBS = 4,
    COMB_SAMPLES = 916,   /* All four comb lines, stored back to back. */
    FX_DECIMATION = 8,    /* The reverb and delay run once per eight output samples. */
    PCM16_TO_Q24 = 512,   /* One 16-bit PCM step in the Q24 mix. */
    SILENCE = 167,        /* Q24 send level treated as silence, about -100 dBFS. */
    LOW_PASS = 944892805, /* Low-pass coefficient 0.22 in signed Q32. */
    LONG_DELAY = 1944,    /* Delays above this many ticks get a longer tail. */
    LONG_TAIL_REPEATS = 24,
    SHORT_TAIL_SECONDS = 8
};

static struct effects_state {
    int16_t delay[FM1_FX_DELAY_SAMPLES], comb[COMB_SAMPLES];
    unsigned index, at[COMBS];
    unsigned quiet; /* Silent input samples so far; UINT32_MAX: cleared and idle. */
    int32_t input[2], filtered[2], output[2];
} effects_state;

static struct {
    int32_t decay, feedback, level;
    unsigned delay, timeout; /* Delay in decimated ticks, timeout in output samples. */
} effects;

void fm1_fx_set(int32_t decay, int32_t feedback, int32_t level, unsigned delay)
{
    effects.decay = decay;
    effects.feedback = feedback;
    effects.level = level;
    effects.delay = delay;
    effects.timeout = delay > LONG_DELAY ? delay * FX_DECIMATION * LONG_TAIL_REPEATS
                                         : FM1_SAMPLE_RATE * SHORT_TAIL_SECONDS;
}

FM1_DSP_CODE void fm1_fx_clear(void)
{
    if (effects_state.quiet == UINT32_MAX)
        return;
    memset(&effects_state, 0, sizeof effects_state);
    effects_state.quiet = UINT32_MAX;
}

FM1_DSP_CODE unsigned fm1_fx_active(void)
{
    return effects_state.quiet != UINT32_MAX;
}

/* Q24 to 16-bit PCM, saturated. */
static FM1_DSP_CODE int16_t effects_sample(int32_t value)
{
    if (value >= FM_Q24_ONE)
        return INT16_MAX;
    if (value <= -FM_Q24_ONE)
        return INT16_MIN;
    return (int16_t)(value / PCM16_TO_Q24);
}

/* Two low-pass stages in series, so the decimated effects do not alias. */
static FM1_DSP_CODE void effects_filter128(int32_t *bus, int32_t *first, int32_t *second)
{
    int32_t stage1 = *first, stage2 = *second;
    for (unsigned i = 0; i < FM1_BLOCK_FRAMES; ++i) {
        int32_t sample = (int32_t)effects_sample(bus[i]) * PCM16_TO_Q24;
        stage1 += (int32_t)(((int64_t)(sample - stage1) * LOW_PASS) >> 32);
        stage2 += (int32_t)(((int64_t)(stage1 - stage2) * LOW_PASS) >> 32);
        bus[i] = stage2;
    }
    *first = stage1;
    *second = stage2;
}

FM1_DSP_CODE void fm1_fx_render(int32_t *left_mix, int32_t *right_mix, int32_t *rev, int32_t *dly)
{
    static FM1_DSP_DATA const unsigned length[COMBS] = {149, 211, 263, 293};
    struct effects_state *s = &effects_state;
    unsigned signal = 0;
    for (unsigned i = 0; i < FM1_BLOCK_FRAMES; ++i)
        if (rev[i] > SILENCE || rev[i] < -SILENCE || dly[i] > SILENCE || dly[i] < -SILENCE) {
            signal = 1;
            break;
        }
    /* Keep running after the input stops until the tail has faded, then go idle. */
    if (signal)
        s->quiet = 0;
    else if (s->quiet == UINT32_MAX)
        return;
    else {
        s->quiet += FM1_BLOCK_FRAMES;
        if (s->quiet >= effects.timeout) {
            fm1_fx_clear();
            return;
        }
    }
    effects_filter128(rev, &s->input[0], &s->filtered[0]);
    effects_filter128(dly, &s->input[1], &s->filtered[1]);
    for (unsigned i = 0; i < FM1_BLOCK_FRAMES; i += FX_DECIMATION) {
        /* Reverb: four parallel feedback combs. */
        unsigned offset = 0;
        int32_t echo[COMBS];
        for (unsigned k = 0; k < COMBS; ++k) {
            unsigned at = offset + s->at[k];
            echo[k] = (int32_t)s->comb[at] * PCM16_TO_Q24;
            s->comb[at] = effects_sample(rev[i] + fm_mul30(echo[k], effects.decay));
            if (++s->at[k] == length[k])
                s->at[k] = 0;
            offset += length[k];
        }
        /* Delay: one circular line, read effects.delay ticks behind the write index. */
        unsigned read = s->index + FM1_FX_DELAY_SAMPLES - effects.delay;
        if (read >= FM1_FX_DELAY_SAMPLES)
            read -= FM1_FX_DELAY_SAMPLES;
        int32_t delayed = (int32_t)s->delay[read] * PCM16_TO_Q24;
        s->delay[s->index] = effects_sample(dly[i] + fm_mul30(delayed, effects.feedback));
        if (++s->index == FM1_FX_DELAY_SAMPLES)
            s->index = 0;
        /* Two combs feed each side; ramp to the new level over the skipped samples. */
        int32_t left_step =
            (fm_mul30((echo[0] + echo[1]) / 4 + delayed, effects.level) - s->output[0]) /
            FX_DECIMATION;
        int32_t right_step =
            (fm_mul30((echo[2] + echo[3]) / 4 + delayed, effects.level) - s->output[1]) /
            FX_DECIMATION;
        int32_t left = s->output[0], right = s->output[1];
        for (unsigned j = 0; j < FX_DECIMATION; ++j) {
            left += left_step;
            right += right_step;
            left_mix[i + j] = fm_add_sat(left_mix[i + j], left);
            right_mix[i + j] = fm_add_sat(right_mix[i + j], right);
        }
        s->output[0] = left;
        s->output[1] = right;
    }
}
