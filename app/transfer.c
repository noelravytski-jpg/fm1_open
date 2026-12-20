/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "instrument.h"
#include "tuning_hook.h"
#include "fm_patch.h"
#include "fm1_engine_control.h"
#include <stdlib.h>
#include <string.h>

/* Project transfer protocol: F0 7D 'F' 'M' 02 cmd token-lo token-hi packed checksum F7.
 * Packing is an LSB-first stream of 8-bit bytes in 7-bit MIDI data. Checksum
 * makes the sum from 7D through checksum zero modulo 128. Replies set cmd bit
 * 6, and begin with status (0 success, 1 empty, 64-error for negative errors).
 * One request at a time; exact retries receive the cached reply. Each reply
 * fits the SDK's 128-byte outgoing queue. Audio never handles file transfers.
 */
enum {
    SYSEX_START = 0xf0,
    SYSEX_END = 0xf7,
    ID_YAMAHA = 0x43,
    ID_PROJECT = 0x7d, /* manufacturer id for non-commercial use */
    ID_REALTIME = 0x7f,
    PROTOCOL_VERSION = 2,
    FRAME_COMMAND = 5, /* byte positions in a project frame */
    FRAME_DATA = 8,
    REPLY_FLAG = 64,   /* added to the command byte; requests stay below it */
    STATUS_ERROR = 64, /* reply status is this minus the negative error */
    CHECKSUM_MASK = 127
};

/* MIDI Machine Control: F0 7F device 06 code F7. */
enum { MIDI_START = 0xfa, MIDI_STOP = 0xfc };

enum { MMC_BYTES = 6, MMC_COMMAND = 6, MMC_ANY_DEVICE = 0x7f, MMC_STOP = 1 };

/* DX7 single voice dump: F0 43 channel 00 01 1B, 155 bytes, checksum, F7. */
enum { DUMP_BYTES = 163, DUMP_DATA = 6, DUMP_VOICE_BYTES = 155, DUMP_CHECKSUM_END = 162 };

enum { FM_BANK_BYTES = 4096 };

enum {
    CMD_INFO = 0,
    CMD_READ_BEGIN = 1,
    CMD_READ = 2,
    CMD_WRITE_BEGIN = 3,
    CMD_WRITE = 4,
    CMD_WRITE_FINISH = 5,
    CMD_CANCEL = 6,
    CMD_SLOT_SAVE = 7,
    CMD_SLOT_LOAD = 8,
    CMD_SLOT_NAME = 9,
    CMD_RENAME = 10,
    CMD_SAMPLES_INFO = 11,
    CMD_SAMPLES_BEGIN = 12,
    CMD_SAMPLES_WRITE = 13,
    CMD_SAMPLES_FINISH = 14,
    CMD_SAMPLES_READ = 15,
    CMD_SAMPLES_CANCEL = 16,
    CMD_ENGINE_STATS = 17,
    CMD_RENDER_STATS = 18,
    CMD_AUDIO_STATS = 19,
    CMD_MASTER_STATE = 20,
    CMD_TUNING_INFO = 21,
    CMD_CAPABILITIES = 22
};

/* What a transfer carries. The target is a track, a bank, or 0 for projects. */
enum {
    KIND_PROJECT = 0,
    KIND_FM_PATCH = 1,
    KIND_PRESET = 2,
    KIND_TUNED_PROJECT = 3,
    KIND_FM_BANK = 4,
    FM_BANKS = 4
};

/* Payload limits of one frame; writes put a 2 or 4 byte offset before the data. */
enum { CHUNK_MAX = 64, SAMPLE_CHUNK_MAX = 128 };

enum { TRANSFER_TIMEOUT_MS = 10000, REPLY_TIMEOUT_MS = 2000 };

enum { PORTS = 3, SEND_FULL = -2 }; /* fm1_midi_send_port: queue full, retry later */

enum { SAMPLES_RECEIVING = 3 }; /* groove_samples_status */

enum { NAME_BYTES = 12, PRINTABLE_FIRST = ' ', PRINTABLE_LAST = '~' };

#ifdef FM1_HOST_TEST
#include <stdatomic.h>
#define TRANSFER_WORD _Atomic(unsigned)
#else
#define TRANSFER_WORD volatile unsigned
#endif

/* One-message mailbox from the MIDI receiver; a nonzero length hands it over. */
static struct {
    uint8_t bytes[192], source;
    TRANSFER_WORD length;
} incoming;

/* The last request and its reply for each port, kept for exact retries. */
static struct reply_cache {
    uint8_t request[192], reply[96];
    unsigned request_length, reply_length, pending;
    uint32_t started;
} replies[PORTS];

static unsigned session_source; /* port that owns the running transfer */
static uint32_t last_activity;
static uint8_t *transfer;
static unsigned transfer_size, transferred, transfer_kind, transfer_target, transfer_writing;

static void barrier(void)
{
#ifndef FM1_HOST_TEST
    __asm__ volatile("csync" ::: "memory");
#endif
}

void fm1_app_sysex(const uint8_t *m, size_t n)
{
    if (!m || n < 6 || n > sizeof incoming.bytes || m[0] != SYSEX_START || m[n - 1] != SYSEX_END ||
        incoming.length)
        return;
    /* Accept project frames, MMC for any device or device 0, and voice dumps. */
    if (!(n >= 8 && m[1] == ID_PROJECT && m[2] == 'F' && m[3] == 'M' && m[4] == PROTOCOL_VERSION) &&
        !(n == MMC_BYTES && m[1] == ID_REALTIME && (m[2] == 0 || m[2] == MMC_ANY_DEVICE) &&
          m[3] == MMC_COMMAND) &&
        !(n == DUMP_BYTES && m[1] == ID_YAMAHA && m[2] < 16 && m[3] == 0 && m[4] == 1 &&
          m[5] == 27))
        return;
    incoming.source = (uint8_t)fm1_midi_input_source();
    memcpy(incoming.bytes, m, n);
    barrier();
    incoming.length = (unsigned)n;
    fm1_control_request();
}

static void transfer_cancel(void)
{
    free(transfer);
    transfer = NULL;
    transfer_size = transferred = transfer_writing = 0;
}

void groove_transfer_init(void)
{
    transfer_cancel();
    incoming.length = 0;
    memset(replies, 0, sizeof replies);
    session_source = FM1_MIDI_USB;
}

static int transfer_begin(unsigned kind, unsigned target, unsigned size, unsigned writing)
{
    /* Every kind has its own targets and exact size. A plain project (kind 0)
     * may also be legacy, and tuned when the sender writes it. */
    if (kind > KIND_FM_BANK ||
        (kind == KIND_FM_BANK && (target >= FM_BANKS || size != FM_BANK_BYTES)) ||
        (kind == KIND_FM_PATCH && (target >= GROOVE_TRACKS || size != PATCH_BYTES)) ||
        (kind == KIND_PRESET &&
         (target >= GROOVE_TRACKS || size != sizeof(struct groove_preset))) ||
        (!kind && (target || (size != GROOVE_PROJECT_BYTES && size != GROOVE_PROJECT_LEGACY_BYTES &&
                              (!writing || size != GROOVE_PROJECT_TUNED_BYTES)))) ||
        (kind == KIND_TUNED_PROJECT && (target || size != GROOVE_PROJECT_TUNED_BYTES)))
        return GROOVE_PROJECT_INVALID;
    if (transfer && transfer_size == size) {
        /* A new session replaces the old one; equal sizes need no new block. */
        memset(transfer, 0, size);
    } else {
        uint8_t *next = calloc(1, size);
        if (!next)
            return GROOVE_PROJECT_MEMORY;
        transfer_cancel();
        transfer = next;
    }
    transfer_size = size;
    transferred = 0;
    transfer_kind = kind;
    transfer_target = target;
    transfer_writing = writing;
    return 0;
}

static unsigned get16(const uint8_t *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(value >> (i * 8U));
}

/* Run one request. Returns the reply status and puts up to 64 bytes in out. */
static int command(unsigned cmd, const uint8_t *data, unsigned n, uint8_t *out, unsigned *count)
{
    int r = GROOVE_PROJECT_INVALID;
    *count = 0;
    /* Additive capability reply; CMD_TUNING_INFO retains its old exact layout. */
    if (cmd == CMD_CAPABILITIES && !n) {
        out[0] = 1;
        out[1] = FM1_FM_PROGRAMS;
        out[2] = FM_BANKS;
        out[3] = (uint8_t)groove_fm_library_available();
        put32(out + 4, GROOVE_SAMPLE_LIMIT);
        out[8] = 3; /* session roles and extended/synchronized delay */
        *count = 9;
        return 0;
    }
    if (cmd == CMD_TUNING_INFO && !n) {
        out[0] = groove_tuning_capture && groove_tuning_apply ? 1 : 0;
        out[1] = GROOVE_PROJECT_TUNED_BYTES & 255;
        out[2] = GROOVE_PROJECT_TUNED_BYTES >> 8;
        put32(out + 3, GROOVE_TUNING_OFFSET - GROOVE_SAMPLE_OFFSET);
        *count = 7;
        return 0;
    }
    if (cmd == CMD_MASTER_STATE && !n) {
        put32(out, groove_master_state());
        *count = 4;
        return 0;
    }
    if (cmd == CMD_AUDIO_STATS && !n) {
        struct fm1_audio_stats stats;
        fm1_audio_stats_read(&stats);
        put32(out, stats.blocks);
        put32(out + 4, stats.short_intervals);
        put32(out + 8, stats.overruns);
        put32(out + 12, stats.peak_ticks);
        *count = 16;
        return 0;
    }
    if (cmd == CMD_RENDER_STATS && !n) {
        struct fm1_render_stats s;
        groove_audio_stats(&s);
        put32(out, s.render_ticks);
        put32(out + 4, s.peak_ticks);
        put32(out + 8, s.midi_ticks);
        put32(out + 12, s.adapted);
        put32(out + 16, s.overloads);
        put32(out + 20, s.voice_capacity);
        put32(out + 24, s.master_gain);
        put32(out + 28, s.deadline_ticks);
        *count = 32;
        return 0;
    }
    if (cmd == CMD_ENGINE_STATS && !n) {
        struct fm1_engine_stats stats;
        fm1_engine_stats_read(&stats);
        put32(out, stats.submitted);
        put32(out + 4, stats.completed);
        put32(out + 8, stats.underruns);
        put32(out + 12, stats.midi_dropped);
        out[16] = (uint8_t)groove_samples_status();
        out[17] = (uint8_t)groove_edit_recording();
        *count = 18;
        return 0;
    }
    if (cmd == CMD_SAMPLES_INFO && !n) {
        out[0] = (uint8_t)groove_samples_status();
        put32(out + 1, groove_samples_size());
        /* Region size, not the new-bank cap: SDK clients require this exact value.
         * groove_samples_begin rejects banks over GROOVE_SAMPLE_LIMIT. */
        put32(out + 5, GROOVE_SAMPLE_BYTES);
        *count = 9;
        return 0;
    }
    if (cmd == CMD_SAMPLES_BEGIN && n == 4)
        return groove_samples_begin(get32(data));
    if (cmd == CMD_SAMPLES_WRITE && n > 4 && n <= 4 + SAMPLE_CHUNK_MAX)
        return groove_samples_write(get32(data), data + 4, n - 4);
    if (cmd == CMD_SAMPLES_FINISH && !n)
        return groove_samples_finish();
    if (cmd == CMD_SAMPLES_READ && n == 5 && data[4] <= CHUNK_MAX) {
        r = groove_samples_read(get32(data), out, data[4]);
        if (!r)
            *count = data[4];
        return r;
    }
    if (cmd == CMD_SAMPLES_CANCEL && !n) {
        groove_samples_cancel();
        return 0;
    }
    if (cmd == CMD_INFO && !n) {
        out[0] = 4; /* project format version */
        out[1] = GROOVE_PROJECT_SLOTS;
        out[2] = (uint8_t)groove_project_slot();
        out[3] = GROOVE_PROJECT_BYTES & 255;
        out[4] = GROOVE_PROJECT_BYTES >> 8;
        out[5] = (uint8_t)groove_clock_mode();
        for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
            out[6 + t] = (uint8_t)groove_source_type(t);
        *count = 14;
        return 0;
    }
    if (cmd == CMD_READ_BEGIN && n == 2) {
        unsigned size = data[0] == KIND_PRESET          ? sizeof(struct groove_preset)
                        : data[0] == KIND_FM_PATCH      ? PATCH_BYTES
                        : data[0] == KIND_FM_BANK       ? FM_BANK_BYTES
                        : data[0] == KIND_TUNED_PROJECT ? GROOVE_PROJECT_TUNED_BYTES
                                                        : GROOVE_PROJECT_BYTES;
        r = transfer_begin(data[0], data[1], size, 0);
        if (!r) {
            r = data[0] == KIND_FM_BANK    ? groove_fm_library_read(data[1], transfer)
                : data[0] == KIND_PRESET   ? groove_timbre_export(data[1], transfer, size)
                : data[0] == KIND_FM_PATCH ? groove_fm_copy(data[1], transfer, NULL)
                                           : groove_project_export(transfer, size);
            if (r)
                transfer_cancel();
            else {
                out[0] = (uint8_t)size;
                out[1] = (uint8_t)(size >> 8);
                *count = 2;
            }
        }
    } else if (cmd == CMD_READ && n == 3 && transfer && !transfer_writing) {
        unsigned at = get16(data), bytes = data[2];
        if (bytes && bytes <= CHUNK_MAX && at <= transfer_size && bytes <= transfer_size - at) {
            memcpy(out, transfer + at, bytes);
            *count = bytes;
            r = 0;
        }
    } else if (cmd == CMD_WRITE_BEGIN && n == 4)
        r = transfer_begin(data[0], data[1], get16(data + 2), 1);
    else if (cmd == CMD_WRITE && n > 2 && n <= 2 + CHUNK_MAX && transfer && transfer_writing) {
        unsigned at = get16(data), bytes = n - 2;
        /* Chunks arrive in order; the reply cache absorbs repeated ones. */
        if (at == transferred && at <= transfer_size && bytes <= transfer_size - at) {
            memcpy(transfer + at, data + 2, bytes);
            transferred += bytes;
            r = 0;
        }
    } else if (cmd == CMD_WRITE_FINISH && n == 4 && transfer && transfer_writing &&
               transferred == transfer_size) {
        /* The request carries the CRC of the whole file. */
        if (get32(data) == ~groove_crc32(~0U, transfer, transfer_size)) {
            r = transfer_kind == KIND_FM_BANK ? groove_fm_library_write(transfer_target, transfer)
                : transfer_kind == KIND_PRESET
                    ? groove_timbre_import(transfer_target, transfer, transfer_size)
                : transfer_kind == KIND_FM_PATCH ? groove_fm_import(transfer_target, transfer)
                                                 : groove_project_import(transfer, transfer_size);
            if (!r)
                transfer_cancel();
        }
    } else if (cmd == CMD_CANCEL && !n) {
        transfer_cancel();
        r = 0;
    } else if (cmd == CMD_SLOT_SAVE && n == 1)
        r = groove_project_save_slot(data[0]);
    else if (cmd == CMD_SLOT_LOAD && n == 1)
        r = groove_project_load_slot(data[0]);
    else if (cmd == CMD_SLOT_NAME && n == 1) {
        char name[NAME_BYTES + 1];
        r = groove_project_info(data[0], name);
        if (r >= 0) {
            memcpy(out, name, NAME_BYTES);
            *count = NAME_BYTES;
        }
    } else if (cmd == CMD_RENAME && n == NAME_BYTES) {
        for (unsigned i = 0; i < n; ++i)
            if (data[i] < PRINTABLE_FIRST || data[i] > PRINTABLE_LAST)
                return GROOVE_PROJECT_INVALID;
        for (unsigned i = 0; i < n; ++i)
            groove_project_rename(i, (char)data[i]);
        r = 0;
    }
    return r;
}

void groove_transfer_poll(void)
{
    uint32_t now = fm1_millis();
    if (transfer && now - last_activity > TRANSFER_TIMEOUT_MS)
        transfer_cancel();
    /* Retry each port independently. A blocked BLE reply never delays USB
     * notes or its transfer ACK. Cached retries also belong to that port. */
    for (unsigned p = 0; p < PORTS; ++p)
        if (replies[p].pending) {
            int r = fm1_midi_send_port(p, replies[p].reply, replies[p].reply_length);
            if (r != SEND_FULL || now - replies[p].started > REPLY_TIMEOUT_MS)
                replies[p].pending = 0;
        }
    unsigned n = incoming.length;
    if (!n)
        return;
    barrier();
    unsigned source = incoming.source;
    struct reply_cache *c = &replies[source];
    if (c->pending)
        return;
    /* An exact retry gets the cached reply; the command must not run twice. */
    if (c->request_length == n && !memcmp(c->request, incoming.bytes, n) && c->reply_length) {
        incoming.length = 0;
        c->started = now;
        if (source == session_source || (!transfer && groove_samples_status() != SAMPLES_RECEIVING))
            last_activity = now;
        c->pending = fm1_midi_send_port(source, c->reply, c->reply_length) == SEND_FULL;
        return;
    }
    /* Keep the last file reply across MMC, voice dumps and rejected frames.
     * These can arrive while the sender is retrying a lost chunk ACK. Hold
     * the incoming mailbox until validation has consumed all of its bytes. */
    const uint8_t *message = incoming.bytes;
    for (unsigned i = 1; i + 1 < n; ++i)
        if (message[i] >= 128)
            goto discard;
    if (message[1] == ID_REALTIME) {
        unsigned code = message[4];
        barrier();
        incoming.length = 0;
        if (groove_midi_clock_accept(source, code == MMC_STOP ? MIDI_STOP : MIDI_START))
            groove_screen_mmc(code);
        return;
    }
    if (message[1] == ID_YAMAHA) {
        unsigned sum = 0;
        for (unsigned i = DUMP_DATA; i < DUMP_CHECKSUM_END; ++i)
            sum += message[i];
        if (!(sum & CHECKSUM_MASK)) {
            uint8_t patch[PATCH_BYTES];
            unsigned channel = message[2];
            memcpy(patch, message + DUMP_DATA, DUMP_VOICE_BYTES);
            patch[PATCH_OPERATORS] = ALL_OPERATORS;
            barrier();
            incoming.length = 0;
            /* Every active track that listens on this channel takes the voice. */
            for (unsigned track = 0; track < GROOVE_TRACKS; ++track)
                if (groove_track_role(track) != GROOVE_TRACK_OFF &&
                    channel == groove_midi_input_channel(track))
                    (void)groove_fm_import(track, patch);
            return;
        }
        goto discard;
    }
    if (n < 10 || message[FRAME_COMMAND] >= REPLY_FLAG)
        goto discard;
    unsigned sum = 0;
    for (unsigned i = 1; i + 1 < n; ++i)
        sum += message[i];
    if (sum & CHECKSUM_MASK)
        goto discard;
    uint8_t data[4 + SAMPLE_CHUNK_MAX], response[1 + CHUNK_MAX];
    /* Unpack the seven-bit stream; nonzero padding makes the frame invalid. */
    unsigned bits = 0, value = 0, bytes = 0;
    for (unsigned i = FRAME_DATA; i + 2 < n; ++i) {
        value |= (unsigned)message[i] << bits;
        bits += 7;
        if (bits >= 8) {
            if (bytes == sizeof data)
                goto discard;
            data[bytes++] = (uint8_t)value;
            value >>= 8;
            bits -= 8;
        }
    }
    if (value || bits >= 7)
        goto discard;
    /* Another port owns the session: answer BUSY without touching its state. */
    if ((transfer || groove_samples_status() == SAMPLES_RECEIVING) && source != session_source) {
        uint8_t busy[12];
        memcpy(busy, message, FRAME_DATA);
        busy[FRAME_COMMAND] |= REPLY_FLAG;
        busy[FRAME_DATA] = STATUS_ERROR - FM1_FLASH_BUSY;
        busy[FRAME_DATA + 1] = 0;
        unsigned sum = 0;
        for (unsigned i = 1; i < sizeof busy - 2; ++i)
            sum += busy[i];
        busy[10] = (uint8_t)((0U - sum) & CHECKSUM_MASK);
        busy[11] = SYSEX_END;
        (void)fm1_midi_send_port(source, busy, sizeof busy);
        goto discard;
    }
    memcpy(c->request, message, n);
    barrier();
    incoming.length = 0;
    c->request_length = n;
    c->reply_length = 0;
    unsigned count = 0;
    int r = command(c->request[FRAME_COMMAND], data, bytes, response + 1, &count);
    if (!r && (transfer || groove_samples_status() == SAMPLES_RECEIVING))
        session_source = source;
    response[0] = (uint8_t)(r < 0 ? STATUS_ERROR - r : r);
    memcpy(c->reply, c->request, FRAME_DATA);
    c->reply[FRAME_COMMAND] |= REPLY_FLAG;
    /* Pack the status and data into seven-bit bytes. */
    unsigned at = FRAME_DATA;
    value = bits = 0;
    for (unsigned i = 0; i <= count; ++i) {
        value |= (unsigned)response[i] << bits;
        bits += 8;
        while (bits >= 7) {
            c->reply[at++] = value & 127U;
            value >>= 7;
            bits -= 7;
        }
    }
    if (bits)
        c->reply[at++] = value & 127U;
    sum = 0;
    for (unsigned i = 1; i < at; ++i)
        sum += c->reply[i];
    c->reply[at++] = (uint8_t)((0U - sum) & CHECKSUM_MASK);
    c->reply[at++] = SYSEX_END;
    c->reply_length = at;
    c->started = last_activity = now;
    c->pending = fm1_midi_send_port(source, c->reply, c->reply_length) == SEND_FULL;
    return;
discard:
    barrier();
    incoming.length = 0;
}
