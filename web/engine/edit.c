/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Modified 2026-10-17: include tuning in dirty/undo state; checkpoint fallible
 * edits only after the engine has allocated the required voices. */
#include "internal.h"
#include "tuning_hook.h"
#include <string.h>

enum {
    PAGE_STEPS = 16,
    CHORD_NOTES = 8,
    CHORD_MASK = 31, /* groove_step.drums of a melodic step: 0 or chord table index + 1 */
    DEFAULT_NOTE = 60,
    MIDI_VALUE_MAX = 127,
    NOTE_WORDS = 4,      /* One bit for each of the 128 MIDI notes. */
    UNDO_MERGE_MS = 400, /* Repeats of one operation within this time share an undo step. */
    HASH_SETTLE_MS = 500
};

/* "None" markers in byte fields. */
enum {
    NO_STEP = 255,
    LOCK_UNUSED = 255,
    EVENT_DROPPED = 255,  /* event.track: skip this queued event */
    KEYS_RESET = 255,     /* event.note: forget all held keys of the track */
    RECORD_STOPPED = 255, /* groove_sequence_record_position results that are not steps */
    RECORD_COUNT_IN = 254
};

/* The scope argument of copy, paste and clear. */
enum { SCOPE_STEP, SCOPE_PAGE, SCOPE_TRACK };

enum { ERROR_OVERFLOW = 1, ERROR_CHORD = 2 }; /* groove_edit_error */

enum { QUEUE_OVERFLOW = 1, QUEUE_RESET = 2 }; /* queue.overflow */

enum {
    MIDI_NOTE_OFF = 0x80,
    MIDI_NOTE_ON = 0x90,
    MIDI_CONTROL = 0xb0,
    MIDI_PROGRAM = 0xc0,
    MIDI_RESET = 0xff,
    CC_ALL_SOUND_OFF = 120,
    CC_ALL_NOTES_OFF = 123,
    DRUM_CHANNEL = 9, /* The last track listens here; see groove_channel. */
    DRUM_TRACK = 7
};

/* Undo tags: quick repeats of the same tag share one undo step. */
enum { UNDO_RECORD = 0x70000, UNDO_PASTE = 0x80000, UNDO_CLEAR = 0x90000, UNDO_REPEAT = 0xa0000 };

static struct groove_project undo;
static struct groove_tuning undo_tuning[GROOVE_TRACKS];
static unsigned undo_ready, undo_busy, undo_tag, undo_time, record_track, edit_error;
static unsigned recording;
static unsigned dirty, clean_hash, check_time, hash_pending;
static uint32_t edit_revision;
/* While recording, per track: the step for stopped entry and the step of the current take. */
static uint8_t cursor[GROOVE_TRACKS], take_step[GROOVE_TRACKS];
/* Note bitmaps: keys held now, and all notes collected for the current step. */
static uint32_t held[GROOVE_TRACKS][NOTE_WORDS], take[GROOVE_TRACKS][NOTE_WORDS];
static unsigned observed; /* Last queue.changed already handled. */

/* All zero (12-TET) when the engine has no tuning support. */
static void capture_tuning(struct groove_tuning t[GROOVE_TRACKS])
{
    if (!groove_tuning_capture || groove_arrangement_tuning_capture(t))
        memset(t, 0, sizeof(struct groove_tuning) * GROOVE_TRACKS);
}

enum { RECORD_QUEUE = 128 };

/* Notes from the MIDI/audio side, waiting for groove_edit_poll on the control task. */
static struct {
    unsigned read, write, overflow, changed, activity[GROOVE_TRACKS];

    struct {
        uint8_t track, note, velocity, step, alt;
    } event[RECORD_QUEUE];
} queue;

static struct {
    struct groove_step step[GROOVE_STEPS];
    struct groove_preset preset;
    struct groove_sequence_options options;
    unsigned count, type, ready;
} clipboard;

/* 32-bit FNV-1a with its standard start value and prime. */
static unsigned project_hash(const struct groove_project *p)
{
    const uint8_t *bytes = (const uint8_t *)p;
    unsigned hash = 2166136261U;
    for (unsigned i = 0; i < sizeof *p; ++i)
        hash = (hash ^ bytes[i]) * 16777619U;
    struct groove_tuning tuning[GROOVE_TRACKS];
    capture_tuning(tuning);
    bytes = (const uint8_t *)tuning;
    for (unsigned i = 0; i < sizeof tuning; ++i)
        hash = (hash ^ bytes[i]) * 16777619U;
    return hash;
}

void groove_project_touch(void)
{
    ++edit_revision;
    dirty = 1;
    hash_pending = 1;
    check_time = fm1_millis();
}

unsigned groove_project_dirty(void)
{
    return dirty;
}

uint32_t groove_edit_revision(void)
{
    return edit_revision;
}

void groove_project_clean(void)
{
    struct groove_project *p = groove_project_scratch();
    if (!groove_arrangement_capture(p)) {
        clean_hash = project_hash(p);
        dirty = 0;
        hash_pending = 0;
    }
}

void groove_edit_init(void)
{
    undo_ready = undo_busy = undo_tag = undo_time = recording = record_track = dirty = clean_hash =
        check_time = hash_pending = 0;
    memset(&clipboard, 0, sizeof clipboard);
    memset(cursor, 0, sizeof cursor);
    memset(held, 0, sizeof held);
    memset(take, 0, sizeof take);
    memset(take_step, NO_STEP, sizeof take_step);
    edit_error = 0;
    queue.read = queue.write = queue.overflow = queue.changed = observed = 0;
    for (unsigned i = 0; i < GROOVE_TRACKS; ++i)
        queue.activity[i] = 0;
}

void groove_edit_forget_history(void)
{
    undo_ready = 0;
}

static void record_keys_reset(unsigned track)
{
    memset(held[track], 0, sizeof held[track]);
    memset(take[track], 0, sizeof take[track]);
    take_step[track] = NO_STEP;
    cursor[track] %= groove_sequence_length(track);
}

void groove_edit_track_reset(unsigned track)
{
    if (track >= GROOVE_TRACKS)
        return;
    /* Called under the render gate: retiring a key's audio ownership also
     * retires its pending recording events, without disturbing other tracks. */
    for (unsigned r = queue.read; r != queue.write; r = (r + 1U) & (RECORD_QUEUE - 1U))
        if (queue.event[r].track == track)
            queue.event[r].track = EVENT_DROPPED;
    record_keys_reset(track);
}

void groove_edit_checkpoint(unsigned operation)
{
    if (undo_busy || recording)
        return;
    unsigned now = fm1_millis();
    if (!undo_ready || operation != undo_tag || now - undo_time > UNDO_MERGE_MS) {
        if (groove_arrangement_capture(&undo))
            return;
        capture_tuning(undo_tuning);
        undo_ready = 1;
        undo_tag = operation;
    }
    undo_time = now;
}

__attribute__((cold, minsize)) int groove_edit_undo(void)
{
    if (!undo_ready || recording)
        return -1;
    struct groove_project *p = groove_project_scratch();
    int r = groove_arrangement_capture(p);
    if (r)
        return r;
    struct groove_tuning current_tuning[GROOVE_TRACKS];
    capture_tuning(current_tuning);
    undo_busy = 1;
    groove_sequence_keep_transport(0);
    r = groove_project_apply(&undo);
    if (!r) {
        /* Both snapshots came from the validated live state. Applying tables
         * cannot fail, and happens only after project allocation succeeds. */
        if (groove_tuning_apply)
            groove_arrangement_tuning_apply(undo_tuning);
        memcpy(undo_tuning, current_tuning, sizeof undo_tuning);
        undo = *p;
        groove_sequence_keep_transport(1);
        dirty = 1;
        groove_project_touch();
        undo_tag = ~0U; /* The next edit always starts a new undo step. */
    }
    undo_busy = 0;
    return r;
}

void groove_edit_record(unsigned enabled, unsigned track, unsigned step)
{
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS)
        return;
    /* The panel calls this every poll; only transitions need the audio gate. */
    if (recording == (enabled != 0)) {
        record_track = track;
        return;
    }
    if (enabled && !recording) {
        groove_edit_checkpoint(UNDO_RECORD);
        edit_error = 0;
        memset(held, 0, sizeof held);
        memset(take, 0, sizeof take);
        memset(take_step, NO_STEP, sizeof take_step);
        for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
            cursor[t] = (uint8_t)(step % groove_sequence_length(t));
    }
    fm1_web_pause();
    queue.read = queue.write;
    queue.overflow = 0;
    recording = enabled != 0;
    fm1_web_resume();
    record_track = track;
    if (!recording)
        memset(held, 0, sizeof held);
}

FM1_DSP_CODE unsigned groove_edit_recording(void)
{
    return recording;
}

unsigned groove_edit_error(void)
{
    return edit_error;
}

unsigned groove_edit_cursor(void)
{
    return cursor[record_track];
}

void groove_edit_seek(unsigned track, unsigned step)
{
    if (track >= GROOVE_TRACKS || step >= groove_sequence_length(track))
        return;
    groove_edit_poll();
    cursor[track] = (uint8_t)step;
    take_step[track] = NO_STEP;
    memset(held[track], 0, sizeof held[track]);
    memset(take[track], 0, sizeof take[track]);
}

FM1_DSP_CODE void groove_edit_midi_changed(void)
{
    ++queue.changed;
}

FM1_DSP_CODE void groove_record_midi(const uint8_t *m, size_t n)
{
    if (!m || n < 1)
        return;
    if (n == 1 && m[0] == MIDI_RESET) {
        queue.overflow = QUEUE_RESET; /* Reset transport/keys without claiming overflow. */
        return;
    }
    unsigned channel = m[0] & 15U, track = channel == DRUM_CHANNEL ? DRUM_TRACK : channel;
    if (track >= GROOVE_TRACKS || groove_channel(track) != channel)
        return;
    unsigned type = m[0] & 0xf0U;
    /* These silence the track: All Sound/Notes Off, or a program change on an FM track. */
    unsigned reset =
        (n == 3 && type == MIDI_CONTROL && (m[1] == CC_ALL_SOUND_OFF || m[1] == CC_ALL_NOTES_OFF) &&
         m[2] <= MIDI_VALUE_MAX) ||
        (n == 2 && type == MIDI_PROGRAM && m[1] <= MIDI_VALUE_MAX &&
         groove_source_type(track) == GROOVE_DX7);
    /* Anything else must be a valid note message. */
    if (!reset && (n != 3 || (type != MIDI_NOTE_ON && type != MIDI_NOTE_OFF) ||
                   m[1] > MIDI_VALUE_MAX || m[2] > MIDI_VALUE_MAX))
        return;
    if (!reset)
        ++queue.activity[track];
    if (!recording || groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return;
    unsigned position = reset ? RECORD_STOPPED : groove_sequence_record_position(track);
    if (position == RECORD_COUNT_IN)
        return;
    unsigned w = queue.write, next = (w + 1U) & (RECORD_QUEUE - 1U);
    if (next == queue.read) {
        queue.overflow = QUEUE_OVERFLOW;
        return;
    }
    queue.event[w].track = (uint8_t)track;
    /* Preserve ordering with notes already queued by the audio callback. */
    queue.event[w].note = reset ? KEYS_RESET : m[1];
    queue.event[w].velocity = type == MIDI_NOTE_ON ? m[2] : 0;
    queue.event[w].step = (uint8_t)position;
    queue.event[w].alt = (uint8_t)groove_alt_held(track);
    queue.write = next;
}

unsigned groove_midi_activity(unsigned track)
{
    return track < GROOVE_TRACKS ? queue.activity[track] : 0;
}

void groove_edit_poll(void)
{
    if (queue.changed != observed) {
        observed = queue.changed;
        groove_project_touch();
    }
    /* Lost events or a MIDI reset: drop the queue and stop recording. */
    if (queue.overflow) {
        if (recording && queue.overflow == QUEUE_OVERFLOW)
            edit_error = ERROR_OVERFLOW;
        fm1_web_pause();
        queue.read = queue.write;
        queue.overflow = 0;
        fm1_web_resume();
        memset(held, 0, sizeof held);
        recording = 0;
    }
    /* At most one full queue per call, so new notes cannot keep this loop busy. */
    for (unsigned budget = 0; budget < RECORD_QUEUE && queue.read != queue.write; ++budget) {
        unsigned r = queue.read;
        unsigned t = queue.event[r].track, note = queue.event[r].note,
                 velocity = queue.event[r].velocity, step = queue.event[r].step,
                 alt = queue.event[r].alt;
        queue.read = (r + 1U) & (RECORD_QUEUE - 1U);
        if (!recording || t >= GROOVE_TRACKS || groove_track_role(t) != GROOVE_TRACK_NORMAL)
            continue;
        if (note == KEYS_RESET) {
            record_keys_reset(t);
            continue;
        }
        unsigned pads = groove_pad_count(t);
        /* Unmapped drum notes must not hold or advance the recording cursor. */
        if (pads && groove_pad_index(t, note) < 0)
            continue;
        unsigned word = note >> 5;
        uint32_t bit = 1U << (note & 31U), was_held = held[t][word] & bit;
        if (velocity)
            held[t][word] |= bit;
        else
            held[t][word] &= ~bit;
        /* Stopped: step entry at the cursor. Playing: the step came with the event. */
        unsigned stopped = step == RECORD_STOPPED;
        if (stopped)
            step = cursor[t];
        if (pads) {
            if (velocity)
                groove_sequence_edit(t, step, note, velocity);
        } else {
            if (take_step[t] != step) {
                memset(take[t], 0, sizeof take[t]);
                take_step[t] = (uint8_t)step;
            }
            if (velocity)
                take[t][word] |= bit;
            uint8_t notes[CHORD_NOTES];
            unsigned count = 0;
            /* Keep ascending MIDI order; a ninth note is enough to reject the chord. */
            for (unsigned k = 0; k < NOTE_WORDS && count <= CHORD_NOTES; ++k) {
                /* Visit the set bits, lowest first. */
                for (uint32_t bits = take[t][k]; bits; bits &= bits - 1U) {
                    if (count == CHORD_NOTES) {
                        ++count;
                        break;
                    }
                    notes[count++] = (uint8_t)(k * 32U + (unsigned)__builtin_ctz(bits));
                }
            }
            if (velocity &&
                (count > CHORD_NOTES || groove_sequence_chord(t, step, notes, count, velocity)))
                edit_error = ERROR_CHORD;
            else if (velocity)
                groove_sequence_alt(t, step, alt);
        }
        /* Chords and pad groups both advance once, on the final key release. */
        uint32_t active = held[t][0] | held[t][1] | held[t][2] | held[t][3];
        if (stopped && was_held && !active && !velocity) {
            cursor[t] = (uint8_t)((cursor[t] + 1U) % groove_sequence_length(t));
            take_step[t] = NO_STEP;
        }
    }
    /* Compare only after an edit settles; never hash in the audio callback. */
    if (hash_pending && fm1_millis() - check_time >= HASH_SETTLE_MS && !recording) {
        struct groove_project *p = groove_project_scratch();
        check_time = fm1_millis();
        if (!groove_arrangement_capture(p)) {
            dirty = project_hash(p) != clean_hash;
            hash_pending = 0;
        }
    }
}

unsigned groove_edit_clipboard_count(void)
{
    return clipboard.ready ? clipboard.count : 0;
}

__attribute__((cold, minsize)) int groove_edit_copy(unsigned track, unsigned step, unsigned scope)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return -1;
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS || scope > SCOPE_TRACK)
        return -1;
    struct groove_project *p = groove_project_scratch();
    int r = groove_arrangement_capture(p);
    if (r)
        return r;
    unsigned first = scope == SCOPE_TRACK  ? 0
                     : scope == SCOPE_PAGE ? step & ~(PAGE_STEPS - 1U)
                                           : step;
    clipboard.count = scope == SCOPE_TRACK ? GROOVE_STEPS : scope == SCOPE_PAGE ? PAGE_STEPS : 1;
    memcpy(clipboard.step, p->step[track] + first, clipboard.count * sizeof clipboard.step[0]);
    clipboard.preset = p->preset[track];
    clipboard.options = p->sequence;
    clipboard.type = p->preset[track].type;
    clipboard.ready = 1;
    /* Keep only the locks of the copied steps, with steps counted from the first one. */
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i) {
        struct groove_parameter_lock *lock = &clipboard.options.lock[i];
        if (lock->track != track || lock->step < first || lock->step >= first + clipboard.count)
            lock->track = LOCK_UNUSED;
        else {
            lock->track = 0;
            lock->step = (uint8_t)(lock->step - first);
        }
    }
    return 0;
}

/* Returns -1 for bad input, -2 if the chord table or the lock table is full. */
__attribute__((cold, minsize)) int groove_edit_paste(unsigned track, unsigned step, unsigned scope)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return -1;
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS || scope > SCOPE_TRACK || !clipboard.ready)
        return -1;
    unsigned first = scope == SCOPE_TRACK  ? 0
                     : scope == SCOPE_PAGE ? step & ~(PAGE_STEPS - 1U)
                                           : step,
             count = scope == SCOPE_TRACK  ? GROOVE_STEPS
                     : scope == SCOPE_PAGE ? PAGE_STEPS
                                           : 1;
    if (count != clipboard.count)
        return -1;
    /* Steps do not convert between drum and melodic tracks; a whole track brings its sound. */
    if (scope != SCOPE_TRACK && ((groove_pad_count(track) != 0) !=
                                 (clipboard.type == GROOVE_808 || clipboard.type == GROOVE_SAMPLE)))
        return -1;
    struct groove_project *p = groove_project_scratch();
    int r = groove_arrangement_capture(p);
    if (r)
        return r;
    if (scope == SCOPE_TRACK)
        p->preset[track] = clipboard.preset;
    memcpy(p->step[track] + first, clipboard.step, count * sizeof clipboard.step[0]);
    unsigned melodic = clipboard.type != GROOVE_808 && clipboard.type != GROOVE_SAMPLE;
    if (melodic) {
        /* Chords that steps outside the pasted range still need. */
        unsigned used = 0;
        for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
            if (p->preset[t].type != GROOVE_808 && p->preset[t].type != GROOVE_SAMPLE)
                for (unsigned s = 0; s < GROOVE_STEPS; ++s)
                    if (t != track || s < first || s >= first + count) {
                        unsigned other = p->step[t][s].drums & CHORD_MASK;
                        if (other)
                            used |= 1U << (other - 1);
                    }
        /* Map each clipboard chord number to an equal or a free entry of this project. */
        unsigned map[GROOVE_CHORDS + 1] = {0};
        for (unsigned s = first; s < first + count; ++s) {
            unsigned id = p->step[track][s].drums & CHORD_MASK;
            if (!id)
                continue;
            if (!map[id]) {
                for (unsigned i = 0; i < GROOVE_CHORDS; ++i)
                    if (!memcmp(p->sequence.chord[i], clipboard.options.chord[id - 1],
                                CHORD_NOTES)) {
                        map[id] = i + 1;
                        break;
                    }
                if (!map[id])
                    for (unsigned i = 0; i < GROOVE_CHORDS; ++i)
                        if (!(used & (1U << i))) {
                            memcpy(p->sequence.chord[i], clipboard.options.chord[id - 1],
                                   CHORD_NOTES);
                            map[id] = i + 1;
                            break;
                        }
                if (!map[id])
                    return -2;
                used |= 1U << (map[id] - 1);
            }
            p->step[track][s].drums = (uint16_t)((p->step[track][s].drums & ~CHORD_MASK) | map[id]);
        }
    }
    /* Replace the range's locks. They name a parameter, so the sound type must match. */
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
        if (p->sequence.lock[i].track == track && p->sequence.lock[i].step >= first &&
            p->sequence.lock[i].step < first + count)
            p->sequence.lock[i].track = LOCK_UNUSED;
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
        if (clipboard.options.lock[i].track != LOCK_UNUSED &&
            (scope == SCOPE_TRACK || clipboard.type == groove_source_type(track))) {
            unsigned slot = GROOVE_LOCKS;
            for (unsigned j = 0; j < GROOVE_LOCKS; ++j)
                if (p->sequence.lock[j].track == LOCK_UNUSED) {
                    slot = j;
                    break;
                }
            if (slot == GROOVE_LOCKS)
                return -2;
            p->sequence.lock[slot] = clipboard.options.lock[i];
            p->sequence.lock[slot].track = (uint8_t)track;
            p->sequence.lock[slot].step += (uint8_t)first;
        }
    if (!groove_project_valid(p))
        return -1;
    if (scope < SCOPE_TRACK) {
        /* A step/page paste edits the pattern only. Preserve live voices,
         * arpeggiators and the transport instead of reloading every engine. */
        groove_edit_checkpoint(UNDO_PASTE + track);
        fm1_web_pause();
        groove_sequence_replace(track, first, p->step[track] + first, count);
        groove_sequence_options_set(&p->sequence);
        fm1_web_resume();
        return 0;
    }
    groove_sequence_keep_transport(0);
    r = groove_project_apply_edit(p, UNDO_PASTE + track);
    if (!r) {
        groove_sequence_keep_transport(1);
        groove_project_touch();
    }
    return r;
}

__attribute__((cold, minsize)) int groove_edit_clear(unsigned track, unsigned step, unsigned scope)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return -1;
    if (track >= GROOVE_TRACKS || step >= GROOVE_STEPS || scope > SCOPE_TRACK)
        return -1;
    unsigned first = scope == SCOPE_TRACK  ? 0
                     : scope == SCOPE_PAGE ? step & ~(PAGE_STEPS - 1U)
                                           : step,
             count = scope == SCOPE_TRACK  ? GROOVE_STEPS
                     : scope == SCOPE_PAGE ? PAGE_STEPS
                                           : 1;
    struct groove_step cells[GROOVE_STEPS];
    memset(cells, 0, sizeof cells);
    for (unsigned s = 0; s < count; ++s)
        cells[s].note = groove_pad_count(track) ? 0 : DEFAULT_NOTE;
    groove_edit_checkpoint(UNDO_CLEAR + track * GROOVE_STEPS + step);
    groove_sequence_replace(track, first, cells, count);
    struct groove_sequence_options options;
    groove_sequence_options_copy(&options);
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
        if (options.lock[i].track == track && options.lock[i].step >= first &&
            options.lock[i].step < first + count)
            options.lock[i].track = LOCK_UNUSED;
    groove_sequence_options_set(&options);
    return 0;
}

/* Lengthen the loop to `steps` by repeating its present steps and locks.
 * Returns -1 for bad input, -2 if the lock table is full. */
__attribute__((cold, minsize)) int groove_edit_repeat(unsigned track, unsigned steps)
{
    if (groove_track_role(track) != GROOVE_TRACK_NORMAL)
        return -1;
    if (track >= GROOVE_TRACKS || steps < PAGE_STEPS || steps > GROOVE_STEPS ||
        (steps & (PAGE_STEPS - 1)))
        return -1;
    unsigned old = groove_sequence_length(track);
    if (steps <= old)
        return -1;
    struct groove_step cells[GROOVE_STEPS];
    groove_sequence_read(track, 0, cells, old);
    for (unsigned s = old; s < steps; ++s)
        cells[s] = cells[s % old];
    struct groove_sequence_options options;
    groove_sequence_options_copy(&options);
    /* Drop locks left on the hidden steps, then copy the locks of the visible ones. */
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
        if (options.lock[i].track == track && options.lock[i].step >= old &&
            options.lock[i].step < steps)
            options.lock[i].track = LOCK_UNUSED;
    for (unsigned s = old; s < steps; ++s)
        for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
            if (options.lock[i].track == track && options.lock[i].step == s % old) {
                unsigned free = 0;
                while (free < GROOVE_LOCKS && options.lock[free].track != LOCK_UNUSED)
                    ++free;
                if (free == GROOVE_LOCKS)
                    return -2;
                options.lock[free] = options.lock[i];
                options.lock[free].step = (uint8_t)s;
                break;
            }
    groove_edit_checkpoint(UNDO_REPEAT + track);
    /* One undo step for all three edits: suppress their own checkpoints. */
    unsigned busy = undo_busy;
    undo_busy = 1;
    groove_sequence_replace(track, 0, cells, steps);
    groove_sequence_options_set(&options);
    groove_sequence_length_set(track, steps);
    undo_busy = busy;
    return 0;
}

__attribute__((cold, minsize)) int groove_timbre_export(unsigned track, uint8_t *data,
                                                        unsigned capacity)
{
    if (track >= GROOVE_TRACKS || !data || capacity < sizeof(struct groove_preset))
        return -1;
    struct groove_project *p = groove_project_scratch();
    int r = groove_project_capture(p);
    if (!r)
        memcpy(data, &p->preset[track], sizeof p->preset[track]);
    return r;
}

__attribute__((cold, minsize)) int groove_timbre_import(unsigned track, const uint8_t *data,
                                                        unsigned bytes)
{
    if (track >= GROOVE_TRACKS || !data || bytes != sizeof(struct groove_preset))
        return -1;
    struct groove_project *p = groove_project_scratch();
    int r = groove_arrangement_capture(p);
    if (r)
        return r;
    struct groove_preset preset;
    memcpy(&preset, data, sizeof preset);
    unsigned old = p->preset[track].type;
    preset.sequence_pages = p->preset[track].sequence_pages; /* Keep this track's loop length. */
    p->preset[track] = preset;
    /* Drum and melodic steps are not compatible: start with an empty pattern. */
    if ((old == GROOVE_808 || old == GROOVE_SAMPLE) !=
        (preset.type == GROOVE_808 || preset.type == GROOVE_SAMPLE))
        for (unsigned s = 0; s < GROOVE_STEPS; ++s) {
            p->step[track][s].drums = 0;
            p->step[track][s].velocity = 0;
            p->step[track][s].note =
                preset.type == GROOVE_808 || preset.type == GROOVE_SAMPLE ? 0 : DEFAULT_NOTE;
        }
    for (unsigned i = 0; i < GROOVE_LOCKS; ++i)
        if (p->sequence.lock[i].track == track)
            p->sequence.lock[i].track = LOCK_UNUSED;
    if (!groove_project_valid(p))
        return -1;
    return groove_timbre_apply(track, p);
}
