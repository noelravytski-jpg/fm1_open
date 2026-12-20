/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "instrument.h"
#include "fm1_engine_control.h"
#include <string.h>
#ifdef FM1_HOST_TEST
#include <stdatomic.h>
#define WORD _Atomic(unsigned)
#else
#define WORD volatile unsigned
#endif

/* Device preferences, not project data: 4 channel nibbles, 8 two-bit modes,
 * ports/local/clock/live flags, and Thru/source-clock fields. */
static struct groove_midi_config config;

enum { PORTS = 3, AUTO_NONE = PORTS }; /* auto_source: no clock source chosen yet */

/* config.flags: bits 0..2 select output ports, bits 6..7 are reserved. */
enum { PORT_MASK = 7, LOCAL_OFF = 8, CLOCK_OUT = 16, LIVE_OUT = 32, FLAGS_RESERVED = 0xc0 };

/* config.thru: bits 0..2 destinations, 3..4 source port, 5..6 clock source
 * (0 is automatic), bit 7 is reserved. */
enum { THRU_SOURCE_SHIFT = 3, CLOCK_SOURCE_SHIFT = 5, FIELD_MASK = 3, THRU_RESERVED = 0x80 };

enum { CLOCK_SOURCE_DIN = 3, CLOCK_TIMEOUT_MS = 2000 };

/* Parameters of groove_midi_setting. */
enum {
    SETTING_MODE,
    SETTING_CHANNEL,
    SETTING_OUTPUTS,
    SETTING_LOCAL,
    SETTING_LIVE,
    SETTING_CLOCK_OUT,
    SETTING_CLOCK_SOURCE,
    SETTING_THRU_SOURCE,
    SETTING_THRU_OUTPUTS
};

enum {
    MIDI_NOTE_OFF = 0x80,
    MIDI_NOTE_ON = 0x90,
    MIDI_CONTROL = 0xb0,
    MIDI_PROGRAM = 0xc0,
    MIDI_PRESSURE = 0xd0,
    MIDI_BEND = 0xe0,
    MIDI_SYSTEM = 0xf0,
    MIDI_SONG_POSITION = 0xf2,
    MIDI_CLOCK = 0xf8,
    MIDI_START = 0xfa,
    MIDI_CONTINUE = 0xfb,
    MIDI_STOP = 0xfc,
    MIDI_RESET = 0xff
};

enum {
    CC_WHEEL = 1,
    CC_VOLUME = 7,
    CC_PEDAL = 64,
    CC_ALL_SOUND_OFF = 120,
    CC_RESET = 121,
    CC_ALL_NOTES_OFF = 123,
    PEDAL_DOWN = 64
};

/* A queued event is one word: status, data 1, data 2, then owner and ports.
 * EVENT_TRACK_RESET stands in the status byte and is never sent as MIDI. */
enum {
    QUEUE = 128,
    EVENT_OWNER_SHIFT = 24,
    EVENT_OWNER_MASK = 31,
    EVENT_PORTS_SHIFT = 29,
    EVENT_TRACK_RESET = 0xf6
};

/* Who holds a note: tracks' generated notes, tracks' played notes, then Thru
 * by channel. A note stays on until its last owner releases it. */
enum { OWNER_PLAYED = 8, OWNER_THRU = 16, OWNERS = 32 };

/* Event queues: two audio lanes (even and odd tracks) and the routing task. */
enum { LANE_ROUTER = 2, LANES = 3 };

enum { RECOVERY_MESSAGES = 5, RECOVERY_BUDGET = 16 };

struct events {
    WORD read, write, lost;
    unsigned seen;
    uint32_t data[QUEUE];
} __attribute__((aligned(32)));
/* One producer per audio owner and one for the MIDI routing task. */
static struct events events[LANES] __attribute__((aligned(32)));

struct output {
    uint8_t held[OWNERS][16]; /* one bit per note */
    /* Channel masks: used, still to be silenced, wanted pedal, pedal sent. */
    uint16_t channels, recover, sustain, sent_sustain;
    uint8_t reset, stop; /* next recovery message; MIDI Stop still to send */
};
static struct output output[PORTS];
static unsigned ready_seen, auto_source = AUTO_NONE;
static uint32_t clock_seen, clock_phase;
static uint32_t resume_phase;
static unsigned clock_first, resume_first, master_running;
static uint32_t dropped;
/* Boards with independent held-key state discard its old MIDI ownership when
 * routing changes. FM1's common panel already retries released keys itself. */
extern void groove_midi_panel_reset(void) __attribute__((weak));
extern void groove_midi_panel_track_reset(unsigned track) __attribute__((weak));

static FM1_AUDIO_CODE void barrier(void)
{
#ifndef FM1_HOST_TEST
    __asm__ volatile("csync" ::: "memory");
#endif
}

/* Length of a message from its status byte. */
static unsigned size(unsigned status)
{
    return status >= MIDI_CLOCK ? 1 : (status & 0xe0U) == MIDI_PROGRAM ? 2 : 3;
}

static unsigned channel(unsigned track)
{
    return (config.channel[track >> 1] >> (4U * (track & 1U))) & 15U;
}

FM1_AUDIO_CODE unsigned groove_midi_mode(unsigned track)
{
    return (config.mode[track >> 2] >> (2U * (track & 3U))) & 3U;
}

void groove_midi_defaults(struct groove_midi_config *c)
{
    static const uint8_t channels[4] = {0x10, 0x32, 0x54, 0x96}; /* low nibble is the even track */
    memcpy(c->channel, channels, sizeof channels);
    memset(c->mode, 0, sizeof c->mode);
    unsigned ports = fm1_midi_output_ports();
    c->flags = (uint8_t)(ports | ((ports & 1U) ? LIVE_OUT : 0));
    /* Thru from DIN, or from USB on boards without a DIN input. */
    c->thru = (fm1_midi_input_ports() & 1U) ? FM1_MIDI_DIN : FM1_MIDI_USB << THRU_SOURCE_SHIFT;
}

int groove_midi_config_valid(const struct groove_midi_config *c)
{
    if ((c->flags & FLAGS_RESERVED) || (c->thru & THRU_RESERVED) ||
        ((c->thru >> THRU_SOURCE_SHIFT) & FIELD_MASK) == 3)
        return 0;
    for (unsigned t = 0; t < 8; ++t)
        if (((c->mode[t >> 2] >> (2U * (t & 3U))) & 3U) == 3)
            return 0;
    return 1;
}

void groove_midi_config_read(struct groove_midi_config *c)
{
    *c = config;
}

/* After a lost message the far end is unknown: silence every used channel. */
static void recover(unsigned port)
{
    struct output *o = &output[port];
    if (!o->recover)
        o->reset = 0;
    o->recover |= o->channels;
    o->sent_sustain = 0;
    if ((config.flags & CLOCK_OUT) && (config.flags & (1U << port)))
        o->stop = 1;
    memset(o->held, 0, sizeof o->held);
}

void groove_midi_panic(void)
{
    fm1_engine_pause();
    for (unsigned i = 0; i < LANES; ++i) {
        events[i].read = events[i].write;
        events[i].seen = events[i].lost;
        recover(i);
    }
    fm1_engine_resume();
}

void groove_midi_config_apply(const struct groove_midi_config *c)
{
    if (!memcmp(&config, c, sizeof config))
        return;
    fm1_engine_pause();
    fm1_engine_stop();
    groove_midi_panic();
    config = *c;
    for (unsigned p = 0; p < PORTS; ++p)
        output[p].sustain = 0;
    barrier();
    groove_midi_clock_reset();
    fm1_engine_resume();
    if (groove_midi_panel_reset)
        groove_midi_panel_reset();
    const uint8_t reset = MIDI_RESET;
    (void)fm1_midi_post(&reset, 1);
}

void groove_midi_clock_reset(void)
{
    auto_source = AUTO_NONE;
    clock_phase = resume_phase = 0;
    clock_first = resume_first = 1;
    master_running = 0;
}

void groove_midi_init(void)
{
    memset(events, 0, sizeof events);
    memset(output, 0, sizeof output);
    groove_midi_defaults(&config);
    ready_seen = dropped = clock_seen = 0;
    groove_midi_clock_reset();
}

unsigned groove_midi_setting(unsigned track, unsigned parameter)
{
    switch (parameter) {
    case SETTING_MODE:
        return groove_midi_mode(track);
    case SETTING_CHANNEL:
        return channel(track);
    case SETTING_OUTPUTS:
        return config.flags & PORT_MASK;
    case SETTING_LOCAL:
        return !(config.flags & LOCAL_OFF);
    case SETTING_LIVE:
        return !!(config.flags & LIVE_OUT);
    case SETTING_CLOCK_OUT:
        return !!(config.flags & CLOCK_OUT);
    case SETTING_CLOCK_SOURCE:
        return (config.thru >> CLOCK_SOURCE_SHIFT) & FIELD_MASK;
    case SETTING_THRU_SOURCE:
        return (config.thru >> THRU_SOURCE_SHIFT) & FIELD_MASK;
    case SETTING_THRU_OUTPUTS:
        return config.thru & PORT_MASK;
    default:
        return 0;
    }
}

static FM1_AUDIO_CODE void enqueue(unsigned lane, unsigned owner, unsigned ports, unsigned status,
                                   unsigned a, unsigned b)
{
    if (!ports && status != EVENT_TRACK_RESET)
        return;
    struct events *q = &events[lane];
    unsigned w = q->write;
    if (w - q->read == QUEUE) {
        ++q->lost;
        return;
    }
    q->data[w & (QUEUE - 1)] =
        status | (a << 8) | (b << 16) | (owner << EVENT_OWNER_SHIFT) | (ports << EVENT_PORTS_SHIFT);
    barrier();
    q->write = w + 1U;
}

FM1_AUDIO_CODE void groove_midi_note(unsigned track, unsigned note, unsigned velocity)
{
    if (!groove_midi_mode(track))
        return;
    unsigned ch = (config.channel[track >> 1] >> (4U * (track & 1U))) & 15U;
    enqueue(track & 1U, track, config.flags & PORT_MASK,
            (velocity ? MIDI_NOTE_ON : MIDI_NOTE_OFF) | ch, note, velocity);
}

FM1_AUDIO_CODE void groove_midi_track_reset(unsigned track)
{
    enqueue(track & 1U, track, config.flags & PORT_MASK, EVENT_TRACK_RESET, 0, 0);
}

FM1_AUDIO_CODE void groove_midi_transport(unsigned owner, uint8_t status)
{
    if (owner || !(config.flags & CLOCK_OUT) || groove_clock_mode())
        return;
    if (status == MIDI_START || status == MIDI_RESET) {
        clock_phase = resume_phase = 0;
        clock_first = resume_first = 1;
        master_running = status == MIDI_START;
        enqueue(0, 0, config.flags & PORT_MASK, MIDI_SONG_POSITION, 0, 0);
    } else if (status == MIDI_CONTINUE) {
        /* Free-running clocks during Stop must not move the paused musical
         * phase. Continue resumes its remaining fraction of a MIDI pulse. */
        if (!master_running) {
            clock_phase = resume_phase;
            clock_first = resume_first;
        }
        master_running = 1;
    } else if (status == MIDI_STOP && master_running) {
        resume_phase = clock_phase;
        resume_first = clock_first;
        master_running = 0;
    }
    enqueue(0, 0, config.flags & PORT_MASK, status == MIDI_RESET ? MIDI_STOP : status, 0, 0);
}

FM1_AUDIO_CODE void groove_midi_clock(unsigned owner, unsigned tempo)
{
    if (owner || !(config.flags & CLOCK_OUT) || groove_clock_mode())
        return;

    /* One minute of samples. Each block adds tempo * 24 pulses per beat. */
    enum { PERIOD = FM1_SAMPLE_RATE * 60U };

    if (clock_first || clock_phase >= PERIOD) {
        if (!clock_first)
            clock_phase -= PERIOD;
        clock_first = 0;
        enqueue(0, 0, config.flags & PORT_MASK, MIDI_CLOCK, 0, 0);
    }
    clock_phase += tempo * 24U * FM1_BLOCK_FRAMES;
}

static unsigned owner_channel(unsigned owner)
{
    return owner < OWNER_THRU ? channel(owner & 7U) : owner - OWNER_THRU;
}

static int held_elsewhere(const struct output *o, unsigned owner, unsigned ch, unsigned note)
{
    for (unsigned i = 0; i < OWNERS; ++i)
        if (i != owner && (o->held[i][note >> 3] & (1U << (note & 7U))) && owner_channel(i) == ch)
            return 1;
    return 0;
}

/* Send to one port, merging notes that several owners hold on one channel. */
static void deliver(unsigned port, unsigned owner, const uint8_t *m)
{
    struct output *o = &output[port];
    unsigned ch = m[0] & 15U, type = m[0] & 0xf0U, note = m[1], bit = 1U << (note & 7U);
    if (o->recover || o->stop)
        return;
    if (m[0] < MIDI_SYSTEM)
        o->channels |= (uint16_t)(1U << ch);
    if (type == MIDI_NOTE_ON || type == MIDI_NOTE_OFF) {
        uint8_t *held = &o->held[owner][note >> 3];
        unsigned on = type == MIDI_NOTE_ON && m[2];
        unsigned drum = owner < OWNER_THRU && groove_pad_count(owner & 7U);
        /* Skip what the owner already sent, but let drum hits retrigger. */
        if (!!(*held & bit) == !!on && !(on && drum))
            return;
        if (on)
            *held |= bit;
        else
            *held &= ~bit;
        if (held_elsewhere(o, owner, ch, note) && !(on && drum))
            return;
        /* Restore a wanted pedal before the first note that needs it. */
        if (on && (o->sustain & (1U << ch)) && !(o->sent_sustain & (1U << ch))) {
            uint8_t pedal[3] = {(uint8_t)(MIDI_CONTROL | ch), CC_PEDAL, 127};
            if (fm1_midi_send_port(port, pedal, 3)) {
                recover(port);
                ++dropped;
                return;
            }
            o->sent_sustain |= (uint16_t)(1U << ch);
        }
    }
    if (fm1_midi_send_port(port, m, size(m[0]))) {
        recover(port);
        ++dropped;
    } else if (type == MIDI_CONTROL && m[1] == CC_PEDAL) {
        if (m[2] >= PEDAL_DOWN)
            o->sent_sustain |= (uint16_t)(1U << ch);
        else
            o->sent_sustain &= (uint16_t)~(1U << ch);
    } else if (type == MIDI_CONTROL && (m[1] == CC_ALL_SOUND_OFF || m[1] == CC_ALL_NOTES_OFF)) {
        for (unsigned i = 0; i < OWNERS; ++i)
            if (owner_channel(i) == ch)
                memset(o->held[i], 0, 16);
    } else if (type == MIDI_CONTROL && m[1] == CC_RESET) {
        o->sustain &= (uint16_t)~(1U << ch);
        o->sent_sustain &= (uint16_t)~(1U << ch);
    }
}

/* Remember the wanted pedal even for a port that is offline now. */
static void send_event(unsigned owner, unsigned ports, const uint8_t *m)
{
    for (unsigned p = 0; p < PORTS; ++p)
        if (ports & (1U << p)) {
            if ((m[0] & 0xf0U) == MIDI_CONTROL && m[1] == CC_PEDAL) {
                unsigned bit = 1U << (m[0] & 15U);
                if (m[2] >= PEDAL_DOWN)
                    output[p].sustain |= bit;
                else
                    output[p].sustain &= ~bit;
            }
            if (ready_seen & (1U << p))
                deliver(p, owner, m);
        }
}

/* Send a Note Off for every note this owner still holds. */
static void release_owner(unsigned owner, unsigned ports)
{
    unsigned ch = owner_channel(owner);
    for (unsigned p = 0; p < PORTS; ++p)
        if (ports & (1U << p)) {
            for (unsigned byte = 0; byte < 16; ++byte) {
                unsigned held = output[p].held[owner][byte];
                while (held) {
                    unsigned bit = (unsigned)__builtin_ctz(held);
                    held &= held - 1;
                    uint8_t off[3] = {(uint8_t)(MIDI_NOTE_OFF | ch), (uint8_t)(byte * 8 + bit), 0};
                    deliver(p, owner, off);
                }
            }
        }
}

void groove_midi_poll(void)
{
    unsigned ready = fm1_midi_ready_ports();
    for (unsigned p = 0; p < PORTS; ++p) {
        if ((ready_seen & ~ready) & (1U << p))
            recover(p);
        if (!(ready & (1U << p)))
            continue;
        struct output *o = &output[p];
        if (o->stop) {
            const uint8_t stop = MIDI_STOP;
            if (fm1_midi_send_port(p, &stop, 1))
                continue;
            o->stop = 0;
        }
        /* Recovery is bounded and independent per port. Retain desired pedal
         * state, restoring it only before a subsequent accepted Note On. */
        for (unsigned work = 0; work < RECOVERY_BUDGET && o->recover; ++work) {
            unsigned ch = (unsigned)__builtin_ctz(o->recover);
            static const uint8_t neutral[RECOVERY_MESSAGES][3] = {
                {MIDI_CONTROL, CC_PEDAL, 0},
                {MIDI_CONTROL, CC_ALL_SOUND_OFF, 0},
                {MIDI_CONTROL, CC_WHEEL, 0},
                {MIDI_BEND, 0, 64},
                {MIDI_PRESSURE, 0, 0}};
            uint8_t m[3];
            memcpy(m, neutral[o->reset], 3);
            m[0] |= ch;
            if (fm1_midi_send_port(p, m, size(m[0])))
                break;
            if (++o->reset == RECOVERY_MESSAGES) {
                o->reset = 0;
                o->recover &= (uint16_t)~(1U << ch);
                o->channels &= (uint16_t)~(1U << ch);
            }
        }
    }
    ready_seen = ready;
    /* A full queue lost events, perhaps Note Offs: drop the rest and recover. */
    for (unsigned i = 0; i < LANES; ++i) {
        struct events *q = &events[i];
        if (q->lost != q->seen) {
            dropped += q->lost - q->seen;
            q->seen = q->lost;
            q->read = q->write;
            for (unsigned p = 0; p < PORTS; ++p)
                recover(p);
        }
    }
    /* Round robin: a dense chord on one owner cannot starve the other's gates
     * or source-routed Thru. Maximum work per control iteration is fixed. */
    for (unsigned work = 0; work < QUEUE; ++work) {
        unsigned found = 0;
        for (unsigned i = 0; i < LANES; ++i) {
            struct events *q = &events[i];
            unsigned r = q->read;
            if (r == q->write)
                continue;
            barrier();
            uint32_t event = q->data[r & (QUEUE - 1)];
            barrier();
            q->read = r + 1;
            unsigned owner = (event >> EVENT_OWNER_SHIFT) & EVENT_OWNER_MASK,
                     ports = event >> EVENT_PORTS_SHIFT;
            uint8_t m[3] = {(uint8_t)event, (uint8_t)(event >> 8), (uint8_t)(event >> 16)};
            if (m[0] == MIDI_RESET) {
                for (unsigned p = 0; p < PORTS; ++p)
                    if (ports & (1U << p))
                        recover(p);
                if (groove_midi_panel_reset)
                    groove_midi_panel_reset();
            } else if (m[0] == EVENT_TRACK_RESET) {
                release_owner(owner, ports);
                release_owner(owner + OWNER_PLAYED, ports);
                if (groove_midi_panel_track_reset)
                    groove_midi_panel_track_reset(owner);
            } else
                send_event(owner, ports, m);
            found = 1;
        }
        if (!found)
            break;
    }
}

/* Play a panel message on every track of its channel, locally and on MIDI out. */
int groove_midi_local(const uint8_t *m, size_t n)
{
    if (!m || !n || n > 3 || m[0] < 0x80 || (n > 1 && m[1] >= 128) || (n > 2 && m[2] >= 128))
        return -1;
    if (m[0] >= MIDI_SYSTEM) {
        if (m[0] == MIDI_RESET)
            groove_midi_panic();
        return fm1_midi_post(m, n);
    }
    unsigned ch = m[0] & 15U, targets = 0;
    if (n != size(m[0]))
        return -1;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (groove_track_role(t) != GROOVE_TRACK_OFF && groove_midi_input_channel(t) == ch)
            targets |= 1U << t;
    /* An Off/unmapped channel is intentionally silent, not a queue failure.
     * The panel interprets failure as a lost key and performs a global reset. */
    if (!targets)
        return 0;
    int result = (config.flags & LOCAL_OFF) ? 0 : fm1_midi_post(m, n);
    if (result) {
        groove_midi_panic();
        return result;
    }
    if (!(config.flags & LIVE_OUT))
        return 0;
    unsigned note = (m[0] & 0xe0U) == MIDI_NOTE_OFF; /* Note Off or Note On */
    for (unsigned track = 0; track < GROOVE_TRACKS; ++track)
        if (targets & (1U << track)) {
            /* The arpeggiator sends its own notes for held keys. */
            if (note && !(config.flags & LOCAL_OFF) && groove_arp_enabled(track) &&
                groove_midi_mode(track))
                continue;
            uint8_t data[3] = {(uint8_t)((m[0] & 0xf0U) | channel(track)), m[1], n > 2 ? m[2] : 0};
            send_event(OWNER_PLAYED + track, config.flags & PORT_MASK, data);
        }
    return 0;
}

void groove_midi_fader(unsigned track, unsigned value)
{
    if (!(config.flags & LIVE_OUT))
        return;
    uint8_t m[3] = {(uint8_t)(MIDI_CONTROL | channel(track)), CC_VOLUME, (uint8_t)value};
    send_event(OWNER_PLAYED + track, config.flags & PORT_MASK, m);
}

/* Nonzero if transport from this port may drive the sequencer. Automatic mode
 * follows the first active source until it has been silent for two seconds. */
int groove_midi_clock_accept(unsigned source, uint8_t status)
{
    if (source >= PORTS)
        return 0;
    if (!groove_clock_mode())
        return !(config.flags & CLOCK_OUT); /* legacy remote transport */
    unsigned choice = (config.thru >> CLOCK_SOURCE_SHIFT) & FIELD_MASK;
    if (choice)
        return source == (choice == CLOCK_SOURCE_DIN ? FM1_MIDI_DIN : choice);
    uint32_t now = fm1_millis();
    if (status == MIDI_CLOCK || status == MIDI_START || status == MIDI_CONTINUE ||
        status == MIDI_SONG_POSITION) {
        if (auto_source == AUTO_NONE || now - clock_seen >= CLOCK_TIMEOUT_MS)
            auto_source = source;
        if (auto_source == source)
            clock_seen = now;
    }
    return source == auto_source;
}

void fm1_app_midi_received(unsigned source, const uint8_t *m, size_t n)
{
    if (source >= PORTS || !m || !n || n > 3)
        return;
    unsigned clock = m[0] == MIDI_CLOCK || m[0] == MIDI_START || m[0] == MIDI_CONTINUE ||
                     m[0] == MIDI_STOP || m[0] == MIDI_SONG_POSITION;
    if (clock && !groove_midi_clock_accept(source, m[0]))
        return;
    (void)fm1_midi_post(m, n);
    if (m[0] == MIDI_RESET)
        enqueue(LANE_ROUTER, 0, (config.flags | config.thru) & PORT_MASK, MIDI_RESET, 0, 0);
    /* Thru never returns a message to the port it came from. */
    if (((config.thru >> THRU_SOURCE_SHIFT) & FIELD_MASK) == source && m[0] != MIDI_RESET &&
        (m[0] < MIDI_SYSTEM || clock)) {
        unsigned ports = config.thru & PORT_MASK & ~(1U << source) & fm1_midi_output_ports();
        enqueue(LANE_ROUTER, OWNER_THRU + (m[0] & 15U), ports, m[0], n > 1 ? m[1] : 0,
                n > 2 ? m[2] : 0);
    }
}

uint32_t groove_midi_dropped(void)
{
    return dropped;
}
