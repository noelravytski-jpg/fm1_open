/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "fm1_engine_control.h"
#include "fm1_device.h"
#include "instrument.h"
#include "sampledrum.h"
#include "fm_patch.h"
#include <string.h>

/* Single bank, no hidden second copy. CRC and a last-written commit word make
 * an interrupted import visibly incomplete. Projects occupy separate sectors.
 * The browser retains/downloads a complete bank before replacing one slot. */
enum {
    BANK_MAGIC = 0x53314d46, /* "FM1S" */
    BANK_VERSION = 1,
    BANK_RATE = 32000, /* Hz */
    BANK_ENTRIES = 16, /* only the first SAMPLE_DRUM_PADS may hold a sample */
    NAME_BYTES = 16
};

struct sample_entry {
    uint32_t offset, frames, bytes;
    char name[NAME_BYTES];
};

static struct sample_header {
    uint32_t magic, version, bytes, crc, commit, rate, reserved[2];
    struct sample_entry entry[BANK_ENTRIES];
    uint8_t padding[32];
} header;

_Static_assert(sizeof header == 512, "sample bank header");

/* Byte positions of the two header words that the bank CRC counts as zero. */
enum {
    CRC_OFFSET = offsetof(struct sample_header, crc),
    COMMIT_OFFSET = offsetof(struct sample_header, commit),
    COMMIT_END = COMMIT_OFFSET + 4
};

/* Values of groove_samples_status(). */
enum { BANK_EMPTY, BANK_VALIDATING, BANK_READY, BANK_RECEIVING, BANK_ERROR };

/* First four bytes of every encoded chunk: version, 0x40 + bits per sample,
 * frames per group, fixed format mark. */
enum { SEA_VERSION = 1, SEA_MODE = 0x45, SEA_GROUP = 20, SEA_MARK = 0x5a };

enum { RECEIVE_TIMEOUT_MS = 10000, WRITE_MAX = 128, READ_MAX = 64 };

enum { PRINTABLE_FIRST = ' ', PRINTABLE_LAST = '~' };

static unsigned state, total, position;
static uint32_t checksum, changed_at;

static uint32_t crc32(uint32_t crc, unsigned offset, const uint8_t *p, unsigned bytes)
{
    /* Treat the stored CRC and commit word as zero, including split writes. */
    static const uint8_t zero[8] = {0};
    if (offset < CRC_OFFSET) {
        unsigned n = bytes < CRC_OFFSET - offset ? bytes : CRC_OFFSET - offset;
        crc = groove_crc32(crc, p, n);
        p += n;
        offset += n;
        bytes -= n;
    }
    if (offset < COMMIT_END && bytes) {
        unsigned n = bytes < COMMIT_END - offset ? bytes : COMMIT_END - offset;
        crc = groove_crc32(crc, zero, n);
        p += n;
        bytes -= n;
    }
    return groove_crc32(crc, p, bytes);
}

static void unbind(void)
{
    fm1_engine_pause();
    groove_samples_stop();
    for (unsigned i = 0; i < SAMPLE_DRUM_PADS; ++i)
        (void)sampledrum_bind(i, NULL, 0, 0, NULL);
    fm1_engine_resume();
}

static int valid(void)
{
    if (header.magic != BANK_MAGIC || header.version != BANK_VERSION || header.commit ||
        header.rate != BANK_RATE || header.bytes < sizeof header ||
        header.bytes > GROOVE_SAMPLE_BYTES || header.reserved[0] || header.reserved[1])
        return 0;
    for (unsigned i = 0; i < sizeof header.padding; ++i)
        if (header.padding[i])
            return 0;
    /* Samples must follow each other without gaps, each as long as its frame
     * count needs in whole chunks. Entries without a pad must be empty. */
    unsigned next = sizeof header;
    for (unsigned i = 0; i < BANK_ENTRIES; ++i) {
        const struct sample_entry *s = &header.entry[i];
        if (s->offset != next || s->frames > SAMPLE_DRUM_MAX_FRAMES ||
            (i >= SAMPLE_DRUM_PADS && (s->frames || s->name[0])) ||
            s->bytes != ((s->frames + (SAMPLE_DRUM_CHUNK_FRAMES - 1)) / SAMPLE_DRUM_CHUNK_FRAMES) *
                            SAMPLE_DRUM_CHUNK_BYTES ||
            s->bytes > header.bytes - next || s->name[NAME_BYTES - 1])
            return 0;
        for (unsigned n = 0; n < NAME_BYTES - 1; ++n)
            if ((uint8_t)s->name[n] &&
                (s->name[n] < PRINTABLE_FIRST || s->name[n] > PRINTABLE_LAST))
                return 0;
        next += s->bytes;
    }
    return next == header.bytes;
}

/* The bank as readable Flash, or NULL if any chunk has a foreign header. */
static const uint8_t *mapped_data(void)
{
    const uint8_t *mapped = fm1_flash_map(GROOVE_SAMPLE_OFFSET, total);
    if (!mapped)
        return NULL;
    for (unsigned p = sizeof header; p < total; p += SAMPLE_DRUM_CHUNK_BYTES)
        if (mapped[p] != SEA_VERSION || mapped[p + 1] != SEA_MODE || mapped[p + 2] != SEA_GROUP ||
            mapped[p + 3] != SEA_MARK)
            return NULL;
    return mapped;
}

static int bind(void)
{
    const uint8_t *mapped = mapped_data();
    if (!mapped)
        return GROOVE_PROJECT_INVALID;
    fm1_engine_pause();
    for (unsigned i = 0; i < SAMPLE_DRUM_PADS; ++i) {
        const struct sample_entry *s = &header.entry[i];
        (void)sampledrum_bind(i, s->frames ? mapped + s->offset : NULL, s->bytes, s->frames,
                              s->name);
    }
    fm1_engine_resume();
    state = BANK_READY;
    return 0;
}

void groove_samples_init(void)
{
    unbind();
    state = total = position = 0;
    checksum = ~0U;
    state = BANK_VALIDATING;
}

void groove_samples_poll(void)
{
    if (state == BANK_RECEIVING && fm1_millis() - changed_at > RECEIVE_TIMEOUT_MS)
        groove_samples_cancel();
    if (state != BANK_VALIDATING)
        return;
    if (!total) {
        if (fm1_flash_size() != GROOVE_FLASH_BYTES) {
            state = BANK_ERROR;
            return;
        }
        int r = fm1_flash_read(GROOVE_SAMPLE_OFFSET, &header, sizeof header);
        if (r == FM1_FLASH_BUSY)
            return;
        if (r) {
            state = BANK_ERROR;
            return;
        }
        if (!valid()) {
            state = BANK_EMPTY;
            return;
        }
        total = header.bytes;
    }
    /* At most eight blocks per call, so that validation never holds up control. */
    uint8_t bytes[512];
    for (unsigned budget = 0; budget < 8 && position < total; ++budget) {
        unsigned n = total - position;
        if (n > sizeof bytes)
            n = sizeof bytes;
        int r = fm1_flash_read(GROOVE_SAMPLE_OFFSET + position, bytes, n);
        if (r == FM1_FLASH_BUSY)
            return;
        if (r) {
            state = BANK_ERROR;
            return;
        }
        checksum = crc32(checksum, position, bytes, n);
        position += n;
    }
    if (position == total && (~checksum != header.crc || bind()))
        state = BANK_ERROR;
}

unsigned groove_samples_status(void)
{
    return state;
}

unsigned groove_samples_size(void)
{
    return state == BANK_READY ? total : 0;
}

int groove_samples_begin(unsigned bytes)
{
    if (bytes < sizeof header || bytes > GROOVE_SAMPLE_LIMIT ||
        fm1_flash_size() != GROOVE_FLASH_BYTES)
        return GROOVE_PROJECT_INVALID;
    unbind();
    /* Erase the commit first, before any old sample bytes can be overwritten. */
    groove_edit_record(0, 0, 0);
    fm1_engine_pause();
    fm1_engine_stop();
    fm1_engine_resume();
    int r = fm1_flash_erase(GROOVE_SAMPLE_OFFSET);
    if (r) {
        state = BANK_ERROR;
        return r;
    }
    state = BANK_RECEIVING;
    total = bytes;
    position = 0;
    checksum = ~0U;
    changed_at = fm1_millis();
    memset(&header, 0, sizeof header);
    return 0;
}

int groove_samples_write(unsigned offset, const uint8_t *data, unsigned bytes)
{
    if (state != BANK_RECEIVING || !data || !bytes || bytes > WRITE_MAX || offset != position ||
        bytes > total - position)
        return GROOVE_PROJECT_INVALID;
    uint8_t copy[WRITE_MAX];
    memcpy(copy, data, bytes);
    /* Keep the header in RAM, but leave the commit word erased on Flash. */
    if (offset < sizeof header) {
        unsigned n = sizeof header - offset;
        if (n > bytes)
            n = bytes;
        memcpy((uint8_t *)&header + offset, data, n);
        for (unsigned i = 0; i < bytes; ++i)
            if (offset + i >= COMMIT_OFFSET && offset + i < COMMIT_END)
                copy[i] = 255;
    }
    /* Requests may straddle a sector. Erase only the as-yet-unwritten sector. */
    unsigned first = offset / FM1_FLASH_SECTOR_BYTES,
             last = (offset + bytes - 1U) / FM1_FLASH_SECTOR_BYTES;
    int r = 0;
    if (offset && !(offset % FM1_FLASH_SECTOR_BYTES))
        r = fm1_flash_erase(GROOVE_SAMPLE_OFFSET + first * FM1_FLASH_SECTOR_BYTES);
    if (!r && last != first)
        r = fm1_flash_erase(GROOVE_SAMPLE_OFFSET + last * FM1_FLASH_SECTOR_BYTES);
    if (!r)
        r = fm1_flash_write(GROOVE_SAMPLE_OFFSET + offset, copy, bytes);
    if (r) {
        state = BANK_ERROR;
        return r;
    }
    checksum = crc32(checksum, offset, data, bytes);
    position += bytes;
    changed_at = fm1_millis();
    return 0;
}

int groove_samples_finish(void)
{
    if (state != BANK_RECEIVING || position != total || header.bytes != total || !valid() ||
        ~checksum != header.crc)
        return GROOVE_PROJECT_INVALID;
    /* Validate codec headers before committing, including data just written
     * through the raw Flash API and not yet visible in the mapped cache. */
    int r = fm1_flash_invalidate(GROOVE_SAMPLE_OFFSET, total);
    if (!r && !mapped_data())
        r = GROOVE_PROJECT_INVALID;
    uint32_t commit = 0;
    if (!r)
        r = fm1_flash_write(GROOVE_SAMPLE_OFFSET + COMMIT_OFFSET, &commit, sizeof commit);
    if (!r)
        r = bind();
    if (r)
        state = BANK_ERROR;
    else
        groove_fm_library_init();
    return r;
}

void groove_samples_cancel(void)
{
    if (state == BANK_RECEIVING)
        state = BANK_ERROR;
}

int groove_samples_read(unsigned offset, uint8_t *data, unsigned bytes)
{
    if (state != BANK_READY || !data || !bytes || bytes > READ_MAX || offset > total ||
        bytes > total - offset)
        return GROOVE_PROJECT_INVALID;
    return fm1_flash_read(GROOVE_SAMPLE_OFFSET + offset, data, bytes);
}
