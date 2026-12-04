/*
 * Bed probes a person fits to a printer that was not built with them (`scribbler attach ID
 * bltouch|crtouch|inductive|tap`): the description's "probes", up to NAPROBE.  Part of
 * printer_boards.c (included after the switch probe); its state is in the World (ap_*), as the
 * probe's pins and the Z motor may be on different chips.
 *
 * Every probe sits on the tool head beside the nozzle ("off": mm in X and Y) and reads the bed
 * there - tilt and bow included (height_beside()).  "z" is the nozzle's height over the bed under
 * the probe at which it triggers.  Each trigger comes at z plus a little scatter ("spread", the
 * standard deviation in mm), drawn anew for every approach from a sequence that only depends on
 * the probe's seed and how many approaches there were - the same in every emulator, the same
 * at every run.
 *
 * kind "servo": a BLTouch (Antclabs, 3.x) or CR-Touch (Creality's copy of it, the same commands).
 * It is told what to do by servo pulses on its control pin, 50 a second, by the high time:
 *    650 us deploy (10 deg)    1165 touch switch mode, alarm release (60)    1475 stow (90)
 *   1780 self-test (120)       1884 store the output mode (130)              1988 5 V output (140)
 *   2091 open drain output (150)                                             2190 reset, alarm release (160)
 * (Klipper's klippy/extras/bltouch.py sends exactly these; the probe acts on a command when it
 * changes, not on every pulse of it - a servo holds its place - and forgets it after 60 ms
 * without pulses.)  Its signal: with the pin out it is low until the pin is pushed in, then a
 * 10 ms high pulse, and the probe pulls its pin up by itself.  In touch switch mode the signal
 * is high for as long as the pin is in - and whenever it is stowed - and the pin stays out.
 * Deployed with the bed already within the pin's reach, the pin cannot come out: alarm - the
 * pin goes up and the signal stays high (Marlin and Klipper read that as "failed to deploy")
 * until a reset or an alarm release.  The self-test strokes the pin ten times (5 s) and ends
 * stowed.  Output mode: 5 V (driven high) or open drain (high through the board's pull-up):
 * the same level to the chip here; kept and reported - a mode set right after "store" is
 * "stored" (BLTouch 3.1's EEPROM; here until the printer is off).
 *
 * kind "switch": a plain switch at a height - an inductive proximity sensor over a steel bed
 * (LJ12A3/LJ18A3, NPN normally open: it pulls its line low near metal, "low": true), or a
 * nozzle that is itself the probe (Voron Tap / OptoTap: "z" below zero, the pre-travel the
 * nozzle is pushed up before the switch trips; no offset).  It lets go again "hyst" mm higher.
 * "drift": mm the trigger height moves for each degree the bed is above 25 C (an inductive
 * sensor's range shrinks warm; 0: none, the default).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

enum {
    AP_DOWN = 1,            /* servo: the pin is out */
    AP_TOUCH = 2,           /* servo: touch switch mode */
    AP_HIT = 4,             /* pushed in / triggered */
    AP_ALARM = 8,           /* servo: alarm (blinking) */
    AP_OD = 16,             /* servo: open drain output */
    AP_STORED = 32,         /* servo: the output mode stored */
    AP_SELFTEST = 64,       /* servo: self-test under way */
};

#define AP_PULSE_NS     (10 * SCALE_MS)     /* a servo probe's trigger pulse */
#define AP_FORGET_NS    (60 * SCALE_MS)     /* no pulse for this long: the last command is forgotten */
#define AP_SELFTEST_NS  (500 * SCALE_MS)    /* one stroke of the self-test (down or up) */

/* a number from 0 to 1 of the probe's sequence: n-th approach */
static double ap_uniform(uint32_t seed, uint32_t n, uint32_t k)
{
    uint64_t x = (uint64_t)seed * 0x9e3779b97f4a7c15ull ^ ((uint64_t)n << 20 | k) * 0xbf58476d1ce4e5b9ull;

    x ^= x >> 31;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 29;
    return ((x >> 11) + 0.5) / 9007199254740992.0;
}

/* the trigger height of the probe's next approach: its z plus a scatter drawn from a normal distribution */
static void ap_draw(BoardState *s, int i)
{
    const AProbe *p = &s->d->aprobe[i];
    uint32_t n = qatomic_fetch_inc(&s->w->ap_count[i]);
    double u = ap_uniform(p->seed, n, 1), v = ap_uniform(p->seed, n, 2);

    s->w->ap_trip[i] = p->z + p->spread * sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

static double ap_height(BoardState *s, int i)
{
    return height_beside(s, s->d->aprobe[i].off[0], s->d->aprobe[i].off[1]);
}

/* where a switch probe trips now: the drawn height and the drift by the bed's warmth */
static double ap_trip_now(BoardState *s, int i)
{
    const AProbe *p = &s->d->aprobe[i];

    return s->w->ap_trip[i] + (p->drift ? p->drift * (s->w->temp[1] - 25) : 0);
}

/* the level of the probe's signal line */
static int ap_level(BoardState *s, int i)
{
    const AProbe *p = &s->d->aprobe[i];
    int32_t st = qatomic_read(&s->w->ap_state[i]);

    if (p->kind == AP_SWITCH) {
        return !!(st & AP_HIT) ^ p->low;
    }
    if (st & AP_SELFTEST) {
        return 0;
    }
    if (st & AP_ALARM) {
        return 1;
    }
    if (st & AP_TOUCH) {
        return !(st & AP_DOWN) || (st & AP_HIT);
    }
    return !!(st & AP_HIT);
}

/* the emulator that has a probe's signal pin sets it as the World says */
static void ap_look(BoardState *s)
{
    int i;

    for (i = 0; i < s->d->naprobe; i++) {
        if (pin_here(s, s->d->aprobe[i].pin[1])) {
            pin_set(s, s->d->aprobe[i].pin[1], ap_level(s, i));
        }
    }
}

static void ap_changed(BoardState *s, int i)
{
    const AProbe *p = &s->d->aprobe[i];
    int32_t st = qatomic_read(&s->w->ap_state[i]);

    ap_look(s);
    board_notify(s, p->pin[1]);
    if (p->kind == AP_SERVO) {
        /* Klipper passes "still homing" between the chips while Z comes down on a probe another chip reads */
        board_slow(s, SLOW_PROBE, (st & AP_DOWN) && p->pin[1] >> 8 != s->axis[AXIS_Z].step_pin >> 8,
                   st & AP_DOWN ? "the attached probe's pin is out" : "the attached probe's pin is in");
    }
}

static void ap_set(BoardState *s, int i, int32_t set, int32_t clear)
{
    int32_t old = qatomic_read(&s->w->ap_state[i]);

    qatomic_set(&s->w->ap_state[i], (old & ~clear) | set);
    if (((old & ~clear) | set) != old) {
        ap_changed(s, i);
    }
}

static void ap_pulse_end(void *opaque)
{
    AProbeRun *r = opaque;

    ap_set(r->board, r->index, 0, AP_HIT);
}

static void ap_selftest(void *opaque)
{
    AProbeRun *r = opaque;
    BoardState *s = r->board;

    if (!(qatomic_read(&s->w->ap_state[r->index]) & AP_SELFTEST)) {
        return;
    }
    if (++r->strokes >= 20) {
        ap_set(s, r->index, 0, AP_SELFTEST | AP_DOWN);
        return;
    }
    ap_set(s, r->index, r->strokes & 1 ? 0 : AP_DOWN, r->strokes & 1 ? AP_DOWN : 0);
    timer_mod(r->timer2, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + AP_SELFTEST_NS);
}

/* a servo command, by the pulse's high time */
static void ap_command(BoardState *s, int i, unsigned us)
{
    static const struct { unsigned us; char cmd; } cmds[] = {
        { 650, 'd' }, { 1165, 't' }, { 1475, 'u' }, { 1780, 's' }, { 1884, 'm' }, { 1988, '5' }, { 2091, 'o' }, { 2190, 'r' },
    };
    AProbeRun *r = &s->ap[i];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    char cmd = 0, before;
    unsigned k;

    for (k = 0; k < ARRAY_SIZE(cmds); k++) {
        if (us + 45 > cmds[k].us && us < cmds[k].us + 45) {
            cmd = cmds[k].cmd;
        }
    }
    if (scribbler_getenv("PROBE_TRACE")) {
        fprintf(stderr, "attached probe %s: pulse %u us -> %c at %.3f s\n", s->d->aprobe[i].name, us, cmd ? cmd : '?', now / 1e9);
    }
    if (now - r->last_at > AP_FORGET_NS) {
        r->last = 0;
    }
    r->last_at = now;
    if (!cmd || cmd == r->last) {
        return;
    }
    before = r->last;
    r->last = cmd;
    switch (cmd) {
    case 'd':
        if (qatomic_read(&s->w->ap_state[i]) & (AP_ALARM | AP_SELFTEST)) {
            break;
        }
        ap_draw(s, i);
        if (ap_height(s, i) <= s->w->ap_trip[i]) {
            /* the bed is in the way: the pin cannot come out */
            fprintf(stderr, "attached probe %s: deployed %.3f mm over the bed - the pin is blocked: alarm\n", s->d->aprobe[i].name, ap_height(s, i));
            ap_set(s, i, AP_ALARM, AP_DOWN | AP_HIT | AP_TOUCH);
        } else {
            ap_set(s, i, AP_DOWN, AP_HIT | AP_TOUCH);
        }
        break;
    case 't':
        ap_set(s, i, AP_TOUCH, AP_ALARM);
        break;
    case 'u':
        ap_set(s, i, 0, AP_DOWN | AP_HIT | AP_TOUCH);
        break;
    case 'r':
        ap_set(s, i, 0, AP_ALARM | AP_DOWN | AP_HIT | AP_TOUCH | AP_SELFTEST);
        break;
    case 's':
        r->strokes = 0;
        ap_set(s, i, AP_SELFTEST | AP_DOWN, AP_ALARM | AP_HIT | AP_TOUCH);
        timer_mod(r->timer2, now + AP_SELFTEST_NS);
        break;
    case '5':                                   /* (a mode set right after "store" is the one stored) */
        ap_set(s, i, before == 'm' ? AP_STORED : 0, AP_OD | (before == 'm' ? 0 : AP_STORED));
        break;
    case 'o':
        ap_set(s, i, AP_OD | (before == 'm' ? AP_STORED : 0), before == 'm' ? 0 : AP_STORED);
        break;
    case 'm':
        break;
    }
}

/* a pin the chip drives: true if it is an attached probe's control pin */
static bool ap_pin_out(BoardState *s, int pin, int level)
{
    int i;

    for (i = 0; i < s->d->naprobe; i++) {
        const AProbe *p = &s->d->aprobe[i];

        if (p->kind == AP_SERVO && pin == p->pin[0]) {
            GD32State *mcu = pin_mcu(s, pin);
            uint64_t now = gd32_cycles(mcu);

            if (level > 0) {
                s->ap[i].rise = now;
                s->ap[i].high = true;
            } else if (level == 0 && s->ap[i].high) {
                s->ap[i].high = false;
                ap_command(s, i, (now - s->ap[i].rise) / (mcu->hz / 1000000));
            }
            return true;
        }
    }
    return false;
}

/* the nozzle has moved: what each probe feels of the bed */
static void ap_check(BoardState *s)
{
    int i;

    for (i = 0; i < s->d->naprobe; i++) {
        const AProbe *p = &s->d->aprobe[i];
        int32_t st = qatomic_read(&s->w->ap_state[i]);
        double h;

        if (p->kind == AP_SWITCH) {
            h = ap_height(s, i);
            if (!(st & AP_HIT) && h <= ap_trip_now(s, i)) {
                ap_set(s, i, AP_HIT, 0);
            } else if ((st & AP_HIT) && h > ap_trip_now(s, i) + p->hyst) {
                ap_draw(s, i);              /* away again: the next approach trips a little elsewhere */
                ap_set(s, i, 0, AP_HIT);
            }
            continue;
        }
        if (!(st & AP_DOWN) || (st & (AP_ALARM | AP_SELFTEST))) {
            continue;
        }
        h = ap_height(s, i);
        if (st & AP_TOUCH) {
            if (!(st & AP_HIT) && h <= s->w->ap_trip[i]) {
                ap_set(s, i, AP_HIT, 0);
            } else if ((st & AP_HIT) && h > s->w->ap_trip[i] + p->hyst) {
                ap_draw(s, i);
                ap_set(s, i, 0, AP_HIT);
            }
        } else if (!(st & AP_HIT) && h <= s->w->ap_trip[i]) {
            /* pushed in: a pulse, and the probe pulls its pin up */
            ap_set(s, i, AP_HIT, AP_DOWN);
            timer_mod(s->ap[i].timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + AP_PULSE_NS);
        }
    }
}

/*
 * A switch probe on another chip than the Z motor: the same slowing as probe_descent() while Z
 * comes down (a servo probe asks for it while its pin is out, in ap_changed()).
 */
static void ap_descent(BoardState *s, bool up)
{
    int i;

    for (i = 0; i < s->d->naprobe; i++) {
        const AProbe *p = &s->d->aprobe[i];

        if (p->kind != AP_SWITCH || p->pin[1] >> 8 == s->axis[AXIS_Z].step_pin >> 8) {
            continue;
        }
        if (up) {
            if (s->ap_down_slow) {
                s->ap_down_slow = false;
                board_slow(s, SLOW_PROBE, false, "Z goes up again (attached probe)");
            }
        } else {
            s->ap_down_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            if (!s->ap_down_slow) {
                s->ap_down_slow = true;
                board_slow(s, SLOW_PROBE, true, "Z comes down on an attached probe that another chip reads");
            }
        }
        return;
    }
}

static void ap_descent_rest(BoardState *s, int64_t now)
{
    if (s->ap_down_slow && now - s->ap_down_at > DESCENT_REST_NS) {
        s->ap_down_slow = false;
        board_slow(s, SLOW_PROBE, false, "Z stands (attached probe)");
    }
}

/* the World at power-on (the first chip's emulator) */
static void ap_world_reset(BoardState *s)
{
    int i;

    for (i = 0; i < NAPROBE; i++) {
        s->w->ap_state[i] = 0;
        s->w->ap_count[i] = 0;
        s->w->ap_trip[i] = 0;
    }
    for (i = 0; i < s->d->naprobe; i++) {
        ap_draw(s, i);
    }
}

static void ap_init(BoardState *s)
{
    int i;

    for (i = 0; i < s->d->naprobe; i++) {
        s->ap[i] = (AProbeRun){ .board = s, .index = i };
        s->ap[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ap_pulse_end, &s->ap[i]);
        s->ap[i].timer2 = timer_new_ns(QEMU_CLOCK_VIRTUAL, ap_selftest, &s->ap[i]);
    }
    ap_look(s);
}

/* the chip with a servo probe's control pin was reset: the probe loses its orders, its pin goes in */
static void ap_chip_reset(BoardState *s)
{
    int i;

    for (i = 0; i < s->d->naprobe; i++) {
        if (s->d->aprobe[i].kind == AP_SERVO && pin_here(s, s->d->aprobe[i].pin[0])) {
            s->ap[i].last = 0;
            ap_set(s, i, 0, AP_DOWN | AP_HIT | AP_TOUCH | AP_SELFTEST);
        }
    }
}

static int desc_pin(const QDict *o, const char *key);
static double desc_num(const QDict *o, const char *key, double otherwise);
static double desc_item(const QList *l, int index, double otherwise);

/* "probes": [{"name", "kind": "servo"|"switch", "variant", "control", "signal", "off": [x, y], "z", "spread", "hyst", "drift", "low", "seed"}] */
static void ap_desc_read(BoardDesc *d, const QDict *o)
{
    QList *l = qdict_get_qlist(o, "probes");
    const QListEntry *e;

    d->naprobe = 0;
    if (!l) {
        return;
    }
    QLIST_FOREACH_ENTRY(l, e) {
        QDict *sub = qobject_to(QDict, qlist_entry_obj(e));
        AProbe *p = &d->aprobe[d->naprobe];
        const char *kind = sub ? qdict_get_try_str(sub, "kind") : NULL;

        if (!kind || d->naprobe >= NAPROBE) {
            continue;
        }
        if (!strcmp(kind, "servo")) {
            p->kind = AP_SERVO;
        } else if (!strcmp(kind, "switch")) {
            p->kind = AP_SWITCH;
        } else {
            error_report("desc: a probe of kind \"%s\"? servo or switch", kind);
            exit(1);
        }
        g_strlcpy(p->name, qdict_get_try_str(sub, "name") ?: "probe", sizeof(p->name));
        g_strlcpy(p->variant, qdict_get_try_str(sub, "variant") ?: "", sizeof(p->variant));
        p->pin[0] = desc_pin(sub, "control");
        p->pin[1] = desc_pin(sub, "signal");
        if (p->pin[1] == NOPIN || (p->kind == AP_SERVO && p->pin[0] == NOPIN)) {
            error_report("desc: the probe %s has no %s pin", p->name, p->pin[1] == NOPIN ? "signal" : "control");
            exit(1);
        }
        p->off[0] = desc_item(qdict_get_qlist(sub, "off"), 0, 0);
        p->off[1] = desc_item(qdict_get_qlist(sub, "off"), 1, 0);
        p->z = desc_num(sub, "z", 2);
        p->spread = MAX(0, desc_num(sub, "spread", 0.003));
        p->hyst = MAX(0, desc_num(sub, "hyst", 0));
        p->drift = desc_num(sub, "drift", 0);
        p->low = qdict_get_try_bool(sub, "low", false);
        p->seed = desc_num(sub, "seed", 1 + d->naprobe);
        d->naprobe++;
    }
}

/* , "probes": [...] for the status */
static void ap_status(BoardState *s, GString *o)
{
    int i;

    if (!s->d->naprobe) {
        return;
    }
    g_string_append(o, ", \"probes\": [");
    for (i = 0; i < s->d->naprobe; i++) {
        const AProbe *p = &s->d->aprobe[i];
        int32_t st = qatomic_read(&s->w->ap_state[i]);

        g_string_append_printf(o, "%s{\"name\": \"%s\", \"kind\": \"%s\", \"triggered\": %s, \"height\": %.4f, \"trips_at\": %.4f, \"approaches\": %u",
                               i ? ", " : "", p->name, p->kind == AP_SERVO ? p->variant : "switch", ap_level(s, i) != p->low ? "true" : "false",
                               ap_height(s, i), p->kind == AP_SWITCH ? ap_trip_now(s, i) : s->w->ap_trip[i], s->w->ap_count[i]);
        if (p->kind == AP_SERVO) {
            g_string_append_printf(o, ", \"pin\": \"%s\", \"touch_mode\": %s, \"alarm\": %s, \"output\": \"%s%s\"",
                                   st & AP_SELFTEST ? "self-test" : st & AP_DOWN ? "out" : "in", st & AP_TOUCH ? "true" : "false",
                                   st & AP_ALARM ? "true" : "false", st & AP_OD ? "open drain" : "5 V", st & AP_STORED ? ", stored" : "");
        }
        g_string_append(o, "}");
    }
    g_string_append(o, "]");
}
