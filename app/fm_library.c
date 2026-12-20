/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "instrument.h"
#include "fm_patch.h"
#include "fm1_device.h"
#include "fm1_engine_control.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Standard 128-byte, seven-bit VMEM voices need 112 bytes on Flash. Each
 * sector consequently has room for its own CRC/commit header. The shared
 * project staging sector holds an entire replacement until recovery finishes;
 * an interrupted write never destroys the last committed bank. */
enum {
    BANK_MAGIC = 0x31424d46, /* "FMB1" */
    BANK_VERSION = 1,
    BANK_BYTES = 4096, /* one Flash sector; also the size of a raw 32-voice bank */
    BANKS = FM1_FM_PROGRAMS / 32,
    BANK_VOICES = 32,
    STAGE = GROOVE_PROJECT_SLOTS * BANK_BYTES,
    RAW_VOICE = 128,
    PACKED_VOICE = RAW_VOICE * 7 / 8,
    COPY_BYTES = 64,
    SAMPLE_BANK_MAGIC = 0x53314d46 /* "FM1S" */
};

/* VMEM holds the values of an expanded patch in the same order, with small
 * fields sharing a byte. An operator starts with the same bytes in both forms. */
enum { OP_COPIED = OP_LEFT_CURVE };

enum {
    VMEM_OP_BYTES = 17,
    VMEM_CURVES = 11,         /* left in bits 0..1, right in bits 2..3 */
    VMEM_SCALING_DETUNE = 12, /* rate scaling in bits 0..2, detune in bits 3..6 */
    VMEM_SENSITIVITY = 13,    /* amplitude in bits 0..1, velocity in bits 2..4 */
    VMEM_LEVEL = 14,
    VMEM_COARSE = 15, /* fixed-frequency flag in bit 0, coarse in bits 1..5 */
    VMEM_FINE = 16
};

/* VMEM globals. */
enum {
    VMEM_PITCH_ENV = 102,
    VMEM_ALGORITHM = 110,
    VMEM_FEEDBACK = 111, /* feedback in bits 0..2, oscillator sync in bit 3 */
    VMEM_LFO = 112,
    VMEM_LFO_FLAGS = 116, /* sync in bit 0, wave in bits 1..3, pitch sensitivity in bits 4..6 */
    VMEM_TRANSPOSE = 117
};

struct bank {
    uint32_t magic, version, index, crc, commit;
    uint8_t voice[BANK_VOICES][PACKED_VOICE];
};

_Static_assert(sizeof(struct bank) <= BANK_BYTES, "DX7 bank and journal fit one sector");

static const struct bank *banks[BANKS]; /* NULL: factory voices */
static int blocked;                     /* Flash error, or an old sample bank covers the library */

/* Largest value the engine accepts for each operator and global parameter. */
static FM1_DSP_DATA const uint8_t op_max[OP_BYTES] = {99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
                                                      3,  3,  7,  3,  7,  99, 1,  31, 99, 14};
static FM1_DSP_DATA const uint8_t global_max[PATCH_NAME - PATCH_PITCH_ENV] = {
    99, 99, 99, 99, 99, 99, 99, 99, 31, 7, 1, 99, 99, 99, 99, 1, 5, 7, 48};

/* Seven-bit values are stored as one bit stream, lowest bit first. A value
 * with shift > 1 continues in the next byte. */
static FM1_DSP_CODE void unpack7(uint8_t raw[RAW_VOICE], const uint8_t packed[PACKED_VOICE])
{
    for (unsigned i = 0; i < RAW_VOICE; ++i) {
        unsigned bit = i * 7U, at = bit >> 3, shift = bit & 7U;
        unsigned value = packed[at] >> shift;
        if (shift > 1)
            value |= (unsigned)packed[at + 1] << (8U - shift);
        raw[i] = (uint8_t)(value & 127U);
    }
}

static void pack7(uint8_t packed[PACKED_VOICE], const uint8_t raw[RAW_VOICE])
{
    memset(packed, 0, PACKED_VOICE);
    for (unsigned i = 0; i < RAW_VOICE; ++i) {
        unsigned bit = i * 7U, at = bit >> 3, shift = bit & 7U;
        packed[at] |= (uint8_t)(raw[i] << shift);
        if (shift > 1)
            packed[at + 1] |= (uint8_t)(raw[i] >> (8U - shift));
    }
}

FM1_DSP_CODE void groove_fm_unpack(uint8_t p[PATCH_BYTES], const uint8_t b[RAW_VOICE])
{
    for (unsigned op = 0; op < FM_OPERATORS; ++op) {
        const uint8_t *v = b + op * VMEM_OP_BYTES;
        uint8_t *q = p + op * OP_BYTES;
        memcpy(q, v, OP_COPIED);
        q[OP_LEFT_CURVE] = v[VMEM_CURVES] & 3U;
        q[OP_RIGHT_CURVE] = (v[VMEM_CURVES] >> 2) & 3U;
        q[OP_RATE_SCALING] = v[VMEM_SCALING_DETUNE] & 7U;
        q[OP_DETUNE] = (v[VMEM_SCALING_DETUNE] >> 3) & 15U;
        q[OP_AMP_SENSITIVITY] = v[VMEM_SENSITIVITY] & 3U;
        q[OP_VELOCITY] = (v[VMEM_SENSITIVITY] >> 2) & 7U;
        q[OP_LEVEL] = v[VMEM_LEVEL];
        q[OP_FIXED] = v[VMEM_COARSE] & 1U;
        q[OP_COARSE] = (v[VMEM_COARSE] >> 1) & 31U;
        q[OP_FINE] = v[VMEM_FINE];
    }
    memcpy(p + PATCH_PITCH_ENV, b + VMEM_PITCH_ENV, 8);
    p[PATCH_ALGORITHM] = b[VMEM_ALGORITHM] & 31U;
    p[PATCH_FEEDBACK] = b[VMEM_FEEDBACK] & 7U;
    p[PATCH_OSC_SYNC] = (b[VMEM_FEEDBACK] >> 3) & 1U;
    memcpy(p + PATCH_LFO_SPEED, b + VMEM_LFO, 4); /* speed, delay and both depths */
    p[PATCH_LFO_SYNC] = b[VMEM_LFO_FLAGS] & 1U;
    p[PATCH_LFO_WAVE] = (b[VMEM_LFO_FLAGS] >> 1) & 7U;
    p[PATCH_PITCH_SENSITIVITY] = (b[VMEM_LFO_FLAGS] >> 4) & 7U;
    memcpy(p + PATCH_TRANSPOSE, b + VMEM_TRANSPOSE, 11); /* transpose and name */
    p[PATCH_OPERATORS] = ALL_OPERATORS;
    /* Some original V15 VMEM parameters are 127 (including rates/detune).
     * Preserve VMEM for round trips; never feed those values to DSP tables. */
    for (unsigned i = 0; i < PATCH_NAME; ++i) {
        unsigned limit =
            i < PATCH_PITCH_ENV ? op_max[i % OP_BYTES] : global_max[i - PATCH_PITCH_ENV];
        if (p[i] > limit)
            p[i] = (uint8_t)limit;
    }
}

void groove_fm_pack(uint8_t b[RAW_VOICE], const uint8_t p[PATCH_BYTES])
{
    for (unsigned op = 0; op < FM_OPERATORS; ++op) {
        uint8_t *v = b + op * VMEM_OP_BYTES;
        const uint8_t *q = p + op * OP_BYTES;
        memcpy(v, q, OP_COPIED);
        v[VMEM_CURVES] = q[OP_LEFT_CURVE] | (q[OP_RIGHT_CURVE] << 2);
        v[VMEM_SCALING_DETUNE] = q[OP_RATE_SCALING] | (q[OP_DETUNE] << 3);
        v[VMEM_SENSITIVITY] = q[OP_AMP_SENSITIVITY] | (q[OP_VELOCITY] << 2);
        v[VMEM_LEVEL] = q[OP_LEVEL];
        v[VMEM_COARSE] = q[OP_FIXED] | (q[OP_COARSE] << 1);
        v[VMEM_FINE] = q[OP_FINE];
    }
    memcpy(b + VMEM_PITCH_ENV, p + PATCH_PITCH_ENV, 8);
    b[VMEM_ALGORITHM] = p[PATCH_ALGORITHM];
    b[VMEM_FEEDBACK] = p[PATCH_FEEDBACK] | (p[PATCH_OSC_SYNC] << 3);
    memcpy(b + VMEM_LFO, p + PATCH_LFO_SPEED, 4);
    b[VMEM_LFO_FLAGS] =
        p[PATCH_LFO_SYNC] | (p[PATCH_LFO_WAVE] << 1) | (p[PATCH_PITCH_SENSITIVITY] << 4);
    memcpy(b + VMEM_TRANSPOSE, p + PATCH_TRANSPOSE, 11);
}

static int voice_valid(const uint8_t raw[RAW_VOICE])
{
    for (unsigned i = 0; i < RAW_VOICE; ++i)
        if (raw[i] > 127)
            return 0;
    return 1;
}

static uint32_t checksum(const struct bank *b)
{
    uint32_t crc = groove_crc32(~0U, b, offsetof(struct bank, crc));
    return ~groove_crc32(crc, b->voice, sizeof b->voice);
}

/* The mapped bank at address, or NULL unless it is complete and committed. */
static const struct bank *read_bank(uint32_t address)
{
    const struct bank *b = (const struct bank *)fm1_flash_map(address, sizeof *b);
    if (!b || b->magic != BANK_MAGIC || b->version != BANK_VERSION || b->index >= BANKS ||
        b->commit || b->crc != checksum(b))
        return NULL;
    return b;
}

/* Old sample banks may reach into the library area; nothing may be written
 * there until such a bank is gone. */
static int conflict(void)
{
    uint32_t header[3]; /* magic, version, total bytes */
    if (fm1_flash_size() < GROOVE_FLASH_BYTES)
        return FM1_FLASH_UNAVAILABLE;
    int r = fm1_flash_read(GROOVE_SAMPLE_OFFSET, header, sizeof header);
    if (r)
        return r;
    return header[0] == SAMPLE_BANK_MAGIC && header[2] > GROOVE_SAMPLE_LIMIT
               ? GROOVE_PROJECT_TUNING_SPACE
               : 0;
}

void groove_fm_library_init(void)
{
    fm1_engine_pause();
    (void)groove_fm_factory_raw(0);
    memset(banks, 0, sizeof banks);
    blocked = conflict();
    if (!blocked) {
        for (unsigned i = 0; i < BANKS; ++i) {
            const struct bank *b = read_bank(GROOVE_LIBRARY_OFFSET + i * FM1_FLASH_SECTOR_BYTES);
            if (b && b->index == i)
                banks[i] = b;
        }
        /* A committed replacement still waiting in staging is the newer one. */
        const struct bank *staged = read_bank(STAGE);
        if (staged)
            banks[staged->index] = staged;
    }
    fm1_engine_resume();
}

unsigned groove_fm_library_available(void)
{
    /* A transient startup read failure must not permanently hide saved banks.
     * Capability/download checks run on the control task, never in rendering. */
    if (blocked)
        groove_fm_library_init();
    return !blocked;
}

FM1_DSP_CODE void groove_fm_program(uint8_t p[PATCH_BYTES], unsigned program)
{
    program %= FM1_FM_PROGRAMS;
    const struct bank *b = banks[program / BANK_VOICES];
    if (b) {
        uint8_t raw[RAW_VOICE];
        unpack7(raw, b->voice[program % BANK_VOICES]);
        groove_fm_unpack(p, raw);
    } else
        groove_fm_factory(p, program);
}

/* The shared staging owner calls this before any project/tuning/library write. */
int groove_fm_library_recover(void)
{
    const struct bank *staged = read_bank(STAGE);
    if (!staged)
        return 0;
    int r = conflict();
    if (r)
        return r;
    unsigned index = staged->index;
    uint32_t address = GROOVE_LIBRARY_OFFSET + index * FM1_FLASH_SECTOR_BYTES;
    fm1_engine_pause();
    banks[index] = staged;
    const struct bank *stored = read_bank(address);
    if (!stored || stored->crc != staged->crc || memcmp(stored, staged, sizeof *stored)) {
        r = fm1_flash_erase(address);
        for (unsigned at = 0; !r && at < sizeof *staged; at += COPY_BYTES) {
            uint8_t buffer[COPY_BYTES];
            unsigned n = sizeof *staged - at;
            if (n > COPY_BYTES)
                n = COPY_BYTES;
            memcpy(buffer, (const uint8_t *)staged + at, n);
            r = fm1_flash_write(address + at, buffer, n);
        }
        stored = r ? NULL : read_bank(address);
        if (!r && (!stored || stored->crc != staged->crc))
            r = FM1_FLASH_IO;
    }
    if (!r) {
        banks[index] = stored;
        r = fm1_flash_erase(STAGE);
    }
    fm1_engine_resume();
    return r;
}

int groove_fm_library_read(unsigned index, uint8_t raw[BANK_BYTES])
{
    if (index >= BANKS || !raw)
        return GROOVE_PROJECT_INVALID;
    int r = conflict();
    if (r)
        return r;
    if (blocked) {
        groove_fm_library_init();
        if (blocked)
            return blocked;
    }
    for (unsigned i = 0; i < BANK_VOICES; ++i) {
        if (banks[index])
            unpack7(raw + i * RAW_VOICE, banks[index]->voice[i]);
        else
            memcpy(raw + i * RAW_VOICE, groove_fm_factory_raw(index * BANK_VOICES + i), RAW_VOICE);
    }
    return 0;
}

int groove_fm_library_write(unsigned index, const uint8_t raw[BANK_BYTES])
{
    if (index >= BANKS || !raw)
        return GROOVE_PROJECT_INVALID;
    for (unsigned i = 0; i < BANK_VOICES; ++i)
        if (!voice_valid(raw + i * RAW_VOICE))
            return GROOVE_PROJECT_INVALID;
    int r = conflict();
    if (r)
        return r;
    if (blocked) {
        groove_fm_library_init();
        if (blocked)
            return blocked;
    }
    r = groove_storage_prepare();
    if (r)
        return r;
    struct bank *b = malloc(sizeof *b);
    if (!b)
        return GROOVE_PROJECT_MEMORY;
    b->magic = BANK_MAGIC;
    b->version = BANK_VERSION;
    b->index = index;
    b->commit = ~0U;
    for (unsigned i = 0; i < BANK_VOICES; ++i)
        pack7(b->voice[i], raw + i * RAW_VOICE);
    b->crc = checksum(b);
    /* Saving identical voices again must not wear the Flash. */
    if (banks[index] && banks[index]->crc == b->crc &&
        !memcmp(banks[index]->voice, b->voice, sizeof b->voice)) {
        free(b);
        return 0;
    }
    fm1_engine_pause();
    r = fm1_flash_erase(STAGE);
    if (!r)
        r = fm1_flash_write(STAGE, b, sizeof *b);
    if (!r) {
        const uint8_t *written = fm1_flash_map(STAGE, sizeof *b);
        if (!written || memcmp(written, b, sizeof *b))
            r = FM1_FLASH_IO;
    }
    if (!r) {
        uint32_t commit = 0;
        r = fm1_flash_write(STAGE + offsetof(struct bank, commit), &commit, sizeof commit);
    }
    /* A driver may report failure after programming the complete commit word.
     * Make subsequent reads agree with reboot recovery in that ambiguous case. */
    const struct bank *staged = read_bank(STAGE);
    if (staged && staged->index == index)
        banks[index] = staged;
    if (!r && !staged)
        r = FM1_FLASH_IO;
    free(b);
    if (!r)
        r = groove_fm_library_recover();
    fm1_engine_resume();
    return r;
}
