/*
 * The printer's sounds, told to the launcher: what a buzzer does, as lines in a file.
 *
 * The emulators make no sound themselves.  Where a printer has a buzzer - on a pin of a
 * controller chip that Klipper drives, on a pin or a PWM channel of the Linux board - its
 * emulator writes down each change of what the buzzer does, and the launcher plays it
 * (host/core/src/sound.rs, gui/sound.h).
 *
 * The file: "sound-<process id>.log" in the directory the emulator runs in, made at the first
 * sound, and only when SCRIBBLER_SOUND is set (the launcher sets it; a run by hand writes
 * nothing).  One line for each change of one buzzer:
 *
 *     <wall ms> <machine ms> <buzzer> <hz> <duty %>
 *
 * wall: this computer's clock, milliseconds since 1970 - when it happened here, which is what a
 * player needs; machine: the emulator's own time.  hz 0: the buzzer went silent.  A buzzer that
 * sounds by itself while its pin is on (an "active" one) is told with its own pitch and duty
 * 100; one that is driven with a square wave (a piezo disc, "passive") with that wave's
 * frequency and duty.
 *
 * ToneWatch finds that out from a pin's edges alone, without work for each edge beyond a few
 * sums: a cycle (rise to rise) under 50 ms is a square wave of that frequency; a pin that
 * stays on is an active buzzer sounding (or a passive one silent); a pin that stays off is
 * silence.  "Stays" is decided a little later, by tone_tick() at the time tone_edge() or
 * tone_tick() last asked for - the change is told with the time of the edge it began at.
 * It needs nothing of the emulator (printer_boards.c's stand-alone test runs it).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SCRIBBLER_SOUND_H
#define SCRIBBLER_SOUND_H

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

#define TONE_MAX_CYCLE_NS   50000000LL      /* a slower wave than 20 Hz is not a tone */
#define TONE_HOLD_NS        3000000LL       /* how long a pin must stay before "it stays", at least */
#define TONE_ACTIVE_HZ      2400            /* an active buzzer's own pitch, where nothing says it */

typedef void ToneSay(void *opaque, const char *name, int64_t wall_us, int64_t ns, int hz, int duty);

typedef struct ToneWatch {
    const char *name;
    int own_hz;                 /* an active buzzer's pitch; 0: a passive one, silent while its pin only stays on */
    ToneSay *say;
    void *opaque;
    bool level, seen;
    int64_t rise_ns, fall_ns, rise_wall, fall_wall;
    int64_t cycle_ns;           /* the last wave's length; 0: none of late */
    int said_hz, said_duty;
    unsigned changes;           /* how often it began to sound */
} ToneWatch;

static inline void tone_tell(ToneWatch *w, int64_t wall_us, int64_t ns, int hz, int duty)
{
    if (hz == w->said_hz && (hz == 0 || abs(duty - w->said_duty) <= 2)) {
        return;
    }
    if (hz && !w->said_hz) {
        w->changes++;
    }
    w->said_hz = hz;
    w->said_duty = duty;
    if (w->say) {
        w->say(w->opaque, w->name, wall_us, ns, hz, duty);
    }
}

/* How long the pin must stay as it is before "it stays": longer than a half wave of the tone it may go on with. */
static inline int64_t tone_hold(const ToneWatch *w)
{
    return w->cycle_ns * 3 / 2 > TONE_HOLD_NS ? w->cycle_ns * 3 / 2 : TONE_HOLD_NS;
}

/* An edge of the pin.  Returns the machine time at which tone_tick() must be called, or 0: no need. */
static inline int64_t tone_edge(ToneWatch *w, int64_t ns, int64_t wall_us, int level)
{
    level = !!level;
    if (w->seen && level == w->level) {
        return 0;
    }
    w->level = level;
    if (!level) {
        w->fall_ns = ns;
        w->fall_wall = wall_us;
        if (!w->seen) {                 /* off from the start */
            w->seen = true;
            return 0;
        }
    } else {
        int64_t cycle = w->seen ? ns - w->rise_ns : 0;

        if (cycle > 0 && cycle < TONE_MAX_CYCLE_NS && w->fall_ns > w->rise_ns) {
            int hz = (int)((1000000000LL + cycle / 2) / cycle);
            int duty = (int)(((w->fall_ns - w->rise_ns) * 100 + cycle / 2) / cycle);
            bool same = w->said_hz && w->cycle_ns && llabs(cycle - w->cycle_ns) * 200 <= w->cycle_ns;

            /* a wave: it began with the rise before this one, unless it only changed */
            if (!same) {
                bool began = !w->cycle_ns;

                tone_tell(w, began ? w->rise_wall : wall_us, began ? w->rise_ns : ns, hz, duty);
            } else {
                tone_tell(w, wall_us, ns, w->said_hz, duty);
            }
            w->cycle_ns = cycle;
        } else {
            w->cycle_ns = 0;
        }
        w->rise_ns = ns;
        w->rise_wall = wall_us;
    }
    w->seen = true;
    return ns + tone_hold(w);
}

/* The time tone_edge() or tone_tick() asked for has come.  Returns the next such time, or 0. */
static inline int64_t tone_tick(ToneWatch *w, int64_t ns)
{
    int64_t since = w->level ? w->rise_ns : w->fall_ns;
    int64_t hold = tone_hold(w);

    if (!w->seen) {
        return 0;
    }
    if (ns - since < hold) {
        return since + hold;
    }
    w->cycle_ns = 0;
    if (w->level && w->own_hz) {
        tone_tell(w, w->rise_wall, w->rise_ns, w->own_hz, 100);
    } else if (w->level) {
        tone_tell(w, w->rise_wall, w->rise_ns, 0, 0);       /* a passive buzzer held on: a click, then nothing */
    } else {
        tone_tell(w, w->fall_wall, w->fall_ns, 0, 0);
    }
    return 0;
}

/* One line of the file; nothing unless SCRIBBLER_SOUND is set. */
#ifndef PRINTER_BOARDS_TEST
static inline void sound_log(const char *name, int64_t wall_us, int64_t ns, int hz, int duty)
{
    static FILE *f;
    static bool tried;

    if (!tried) {
        tried = true;
        if (g_getenv("SCRIBBLER_SOUND")) {
            g_autofree char *path = g_strdup_printf("sound-%" PRId64 ".log", (int64_t)getpid());

            f = fopen(path, "a");
        }
    }
    if (f) {
        fprintf(f, "%.3f %.3f %s %d %d\n", wall_us / 1e3, ns / 1e6, name, hz, duty);
        fflush(f);
    }
}

static inline void sound_log_say(void *opaque, const char *name, int64_t wall_us, int64_t ns, int hz, int duty)
{
    sound_log(name, wall_us, ns, hz, duty);
}
#endif

#endif
