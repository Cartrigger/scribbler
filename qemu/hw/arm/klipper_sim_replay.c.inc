/*
 * A recorded conversation between a printer's Klipper and one of its chips, played into the
 * simulated chip, and what the simulated chip answers compared with what the recorded chip
 * answered.  tools/simchip-replay.py builds and runs this:
 *     cc -DKLIPPER_SIM_REPLAY -x c -o replay klipper_sim.c.inc -lm
 *     ./replay DICTIONARY.json tap-CHIP.log [-v]
 *
 * The recording is a run's tap-<chip>.log: lines "seconds > hex" (to the chip) and "seconds <
 * hex" (from it), seconds of the recording computer.  The chip's clock at each line is taken
 * from the recorded chip's own answers to get_clock and get_uptime, so the simulated chip is
 * given every command at the clock the recorded one had when it came.
 *
 * There is no printer behind the replayed chip.  What the recorded chip saw of its printer is
 * taken from its answers where that can be done: an analogue input reads what the next
 * recorded report says it read; a stepper driver answers what it answered; an end switch
 * closes when the recorded chip said its trsync triggered for it.  Gauges, fans' speed
 * signals, buttons and the accelerometer are not played: their messages are counted only.
 *
 * "Equivalent" is: the same messages - for those that repeat by the clock, as many within 2 %
 * and 3; the others exactly as many - and, in their order for each oid:
 *   config             crc and move_count the same once configured
 *   analog_in_state    next_clock the same to the tick; the value within 1 %
 *   tmcuart_response   the same bytes
 *   trsync_state       a trigger: the same reason, its clock within 2 ms
 *   stepper_position   within 160 steps: a stop by the chip's own switch is replayed to a sample's time, but one
 *                      the printer's computer orders comes at the recording computer's time of it, known to
 *                      some 20 ms of the chip's clock
 * Every difference is printed; the exit status is 1 if there is any.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>

typedef struct RMsg {
    double t;                           /* the recording's seconds (a replayed one: of the command it followed) */
    uint64_t clock;                     /* the simulated chip's clock when it sent it */
    int which, id;                      /* KR_... (-1: another), the number on the line */
    int64_t v[KS_ARGS];                 /* by the dictionary's order */
    uint8_t data[64];
    int dlen, nargs;
} RMsg;

typedef struct RFmt {
    char name[KS_NAME], arg[KS_ARGS][KS_NAME], type[KS_ARGS];
    int nargs;
    bool known;
} RFmt;

typedef struct RPoint {
    double t;
    uint64_t clock;
    int epoch;
} RPoint;

typedef struct RPin {
    uint64_t clock;
    int pin, level;
} RPin;

static struct {
    KSim *k;
    RFmt fmt[KS_IDS];                   /* the chip's messages by number */
    RMsg *rec, *sim;
    int nrec, nsim, cap_rec, cap_sim;
    RPoint *map;
    int nmap;
    uint64_t wake;
    int input[256];
    RPin pins[4096];
    int npins;
    bool restart, verbose;
    uint32_t adc_next[KS_OIDS], adc_span[KS_OIDS];   /* each analogue input's last next_clock; first sample to last, ticks */
    bool adc_have[KS_OIDS];
    int tmc_asked[KS_OIDS];             /* how many exchanges each driver line has had */
    double now_t;
    int differences;
} R;

static void r_fmt_leaf(void *ctx, int depth, char key[4][192], int index, const char *text, bool is_string)
{
    if (depth == 2 && (!strcmp(key[0], "responses") || !strcmp(key[0], "output")) && !is_string) {
        int id = atoi(text);

        if (KS_ID(id) >= 0 && KS_ID(id) < KS_IDS) {
            RFmt *f = &R.fmt[KS_ID(id)];

            f->known = true;
            snprintf(f->name, sizeof(f->name), "%.*s", (int)strcspn(key[1], " "), key[1]);
            f->nargs = !strcmp(key[0], "output") ? 0 : ks_format_args(key[1], f->arg, f->type);
            if (!strcmp(key[0], "output")) {
                /* a printed line: its arguments are what its % say; taken as numbers */
                const char *p;

                snprintf(f->name, sizeof(f->name), "#%.40s", key[1]);
                for (p = strchr(key[1], '%'); p && f->nargs < KS_ARGS; p = strchr(p + 1, '%')) {
                    f->type[f->nargs] = 'v';
                    f->arg[f->nargs++][0] = 0;
                }
            }
        }
    }
}

static int r_arg(const RMsg *m, const char *name)
{
    const RFmt *f = &R.fmt[KS_ID(m->id)];
    int i;

    for (i = 0; i < f->nargs; i++) {
        if (!strcmp(f->arg[i], name)) {
            return i;
        }
    }
    return -1;
}

static int64_t r_val(const RMsg *m, const char *name)
{
    int i = r_arg(m, name);

    return i < 0 ? 0 : m->v[i];
}

/* the messages of a block's payload, added to a list */
static void r_decode(const uint8_t *b, int len, double t, uint64_t clock, RMsg **list, int *n, int *cap)
{
    int i = 2;

    while (i < len - 3) {
        RMsg m = { .t = t, .clock = clock, .which = -1 };
        int64_t id;
        const RFmt *f;
        int a, w;

        if (!ks_get_vlq(b, len - 3, &i, &id) || KS_ID(id) < 0 || KS_ID(id) >= KS_IDS || !R.fmt[KS_ID(id)].known) {
            return;
        }
        f = &R.fmt[KS_ID(id)];
        m.id = id;
        m.nargs = f->nargs;
        for (a = 0; a < f->nargs; a++) {
            if (f->type[a] == 's') {
                if (i >= len - 3) {
                    return;
                }
                m.dlen = b[i] < 64 ? b[i] : 63;
                memcpy(m.data, b + i + 1, m.dlen);
                i += 1 + b[i];
                m.v[a] = m.dlen;
            } else if (!ks_get_vlq(b, len - 3, &i, &m.v[a])) {
                return;
            }
        }
        for (w = 0; w < KR_N; w++) {
            if (!strcmp(ks_rsps[w].name, f->name)) {
                m.which = w;
            }
        }
        if (*n == *cap) {
            *cap = *cap ? 2 * *cap : 1024;
            *list = realloc(*list, *cap * sizeof(RMsg));
        }
        (*list)[(*n)++] = m;
    }
}

/* whole blocks out of a direction's bytes; what is left stays in buf */
static void r_blocks(uint8_t *buf, int *len, double t, void (*block)(const uint8_t *b, int blen, double t))
{
    while (*len) {
        int blen = buf[0];
        uint16_t crc;

        if (blen < 5 || blen > KS_BLOCK_MAX) {
            memmove(buf, buf + 1, --*len);
            continue;
        }
        if (*len < blen) {
            return;
        }
        crc = ks_crc16(buf, blen - 3);
        if (buf[blen - 1] != 0x7e || buf[blen - 3] != crc >> 8 || buf[blen - 2] != (crc & 0xff)) {
            memmove(buf, buf + 1, --*len);
            continue;
        }
        block(buf, blen, t);
        memmove(buf, buf + blen, *len - blen);
        *len -= blen;
    }
}

static void r_rec_block(const uint8_t *b, int blen, double t)
{
    r_decode(b, blen, t, 0, &R.rec, &R.nrec, &R.cap_rec);
}

/* ---- the recorded chip's clock at the recording's seconds ---- */

static void r_build_map(void)
{
    uint64_t last = 0;
    int i, epoch = 0;
    bool have = false;

    for (i = 0; i < R.nrec; i++) {
        const RMsg *m = &R.rec[i];
        uint64_t c;

        if (m->which == KR_UPTIME) {
            c = (uint64_t)(uint32_t)r_val(m, "high") << 32 | (uint32_t)r_val(m, "clock");
            if (have && c + (uint64_t)R.k->freq < last) {
                epoch++;                /* the chip had started again */
            }
        } else if (m->which == KR_CLOCK && have) {
            c = last + (uint32_t)((uint32_t)r_val(m, "clock") - (uint32_t)last);
        } else if (m->which == KR_TRSYNC_STATE && have && (r_val(m, "can_trigger") || r_val(m, "clock"))) {
            /* a report while it waits, or of its trigger: sent at the clock it says (so what the printer's computer says to a trigger comes after it here too) */
            c = last + (uint32_t)((uint32_t)r_val(m, "clock") - (uint32_t)last);
        } else if (m->which == KR_ANALOG_IN_STATE && have && r_val(m, "oid") >= 0 && r_val(m, "oid") < KS_OIDS) {
            /* a reading's report: sent when its last sample was taken, which is the report before's next_clock and the samples' time on */
            int oid = r_val(m, "oid");
            uint32_t begin = R.adc_next[oid];
            bool had = R.adc_have[oid];

            R.adc_next[oid] = r_val(m, "next_clock");
            R.adc_have[oid] = true;
            if (!had) {
                continue;
            }
            c = last + (uint32_t)(begin + R.adc_span[oid] - (uint32_t)last);
        } else {
            continue;
        }
        if (have && c > last + (uint64_t)(R.k->freq * 30)) {
            continue;                   /* (a clock from before the last one, taken for one far ahead) */
        }
        have = true;
        last = c;
        R.map = realloc(R.map, (R.nmap + 1) * sizeof(RPoint));
        R.map[R.nmap++] = (RPoint){ m->t, c, epoch };
    }
}

static uint64_t r_clock_at(double t, int epoch)
{
    const RPoint *a = NULL, *b = NULL;
    double rate = R.k->freq, c;
    int i;

    for (i = 0; i < R.nmap; i++) {
        if (R.map[i].epoch != epoch) {
            continue;
        }
        if (R.map[i].t <= t) {
            a = &R.map[i];
        } else if (!b) {
            b = &R.map[i];
        }
    }
    if (a && b) {
        return a->clock + (uint64_t)((t - a->t) / (b->t - a->t) * (double)(b->clock - a->clock));
    }
    if (!a && !b) {
        return 0;
    }
    /* outside what was asked: at the rate of the nearest stretch of this start (else the stated one) */
    for (i = 0; i + 1 < R.nmap; i++) {
        if (R.map[i].epoch == epoch && R.map[i + 1].epoch == epoch && R.map[i + 1].t > R.map[i].t) {
            rate = (double)(R.map[i + 1].clock - R.map[i].clock) / (R.map[i + 1].t - R.map[i].t);
            if (a) {
                continue;               /* the last such stretch */
            }
            break;                      /* the first */
        }
    }
    c = (a ? (double)a->clock : (double)b->clock) + (t - (a ? a->t : b->t)) * rate;
    return c < 0 ? 0 : (uint64_t)c;
}

/* ---- the board the replayed chip is on: what the recording says of it ---- */

/* the n-th recorded message of this kind for this oid (n from 0) */
static const RMsg *r_rec_nth(int which, int oid, int n)
{
    int i;

    for (i = 0; i < R.nrec; i++) {
        if (R.rec[i].which == which && r_val(&R.rec[i], "oid") == oid && n-- == 0) {
            return &R.rec[i];
        }
    }
    return NULL;
}

static int r_sim_count(int which, int oid)
{
    int i, n = 0;

    for (i = 0; i < R.nsim; i++) {
        n += R.sim[i].which == which && r_val(&R.sim[i], "oid") == oid;
    }
    return n;
}

static void r_send(void *o, const uint8_t *b, int len)
{
    r_decode(b, len, R.now_t, R.k ? R.k->now : 0, &R.sim, &R.nsim, &R.cap_sim);
}

static void r_wake_at(void *o, uint64_t clock)
{
    R.wake = clock;
}

static void r_pin_out(void *o, int pin, int level)
{
}

static void r_pin_input(void *o, int pin, int pull)
{
}

static int r_pin_in(void *o, int pin)
{
    return R.input[pin & 0xff];
}

static unsigned r_adc(void *o, int pin)
{
    int i;

    for (i = 0; i < R.k->noid; i++) {
        KsObj *a = R.k->oid[i];

        if (a && a->kind == KO_ANALOG_IN && a->u.adc.pin == pin && a->tm.at == 0 && a->u.adc.sample_count) {
            /* (the one whose timer is running now: it is out of the heap while it runs) */
            const RMsg *m = r_rec_nth(KR_ANALOG_IN_STATE, i, r_sim_count(KR_ANALOG_IN_STATE, i));
            int n = a->u.adc.sample_count ? a->u.adc.sample_count : 1;
            int64_t sum = m ? r_val(m, "value") : 0;

            /* the recorded sum, spread over the samples */
            return sum / n + (a->u.adc.state < sum % n);
        }
    }
    return 0;
}

static int r_tmc(void *o, int tx_pin, int rx_pin, const uint8_t *msg, int len, uint8_t answer[8])
{
    int i;

    for (i = 0; i < R.k->noid; i++) {
        KsObj *t = R.k->oid[i];

        if (t && t->kind == KO_TMCUART && t->u.tmc.tx_pin == tx_pin) {
            const RMsg *m = r_rec_nth(KR_TMCUART, i, R.tmc_asked[i]++);

            if (m && m->dlen == 10) {
                return ks_tmc_unpack(m->data, 10, answer);
            }
        }
    }
    return 0;
}

/* the gauges at rest: an averaging ends, a stream of readings flows, nothing ever touches */
static bool r_gauge(void *o, int clk, int sda, int32_t *value)
{
    static uint64_t last[256];
    bool ready = R.k->now >= last[clk & 0xff] + (uint64_t)(R.k->freq / 80);

    if (ready && value) {
        *value = 83000;
        last[clk & 0xff] = R.k->now;
    }
    return ready;
}

static void r_restart(void *o)
{
    R.restart = true;
}

static void r_say(void *o, const char *text)
{
    if (R.verbose) {
        printf("    the simulated chip: %s\n", text);
    }
}

static void r_run(uint64_t until)
{
    for (;;) {
        uint64_t next = R.wake;
        int i, first = -1;

        for (i = 0; i < R.npins; i++) {
            if (first < 0 || R.pins[i].clock < R.pins[first].clock) {
                first = i;
            }
        }
        if (first >= 0 && R.pins[first].clock <= until && R.pins[first].clock <= next) {
            ksim_run(R.k, R.pins[first].clock);
            R.input[R.pins[first].pin & 0xff] = R.pins[first].level;
            R.pins[first] = R.pins[--R.npins];
            continue;
        }
        if (next > until) {
            break;
        }
        ksim_run(R.k, next);
    }
    ksim_run(R.k, until);
}

/*
 * A command to the chip, before the chip gets it.  endstop_home: when did the recorded chip's
 * switch close?  When its trsync triggered with this homing's reason: the pin goes to the
 * wanted level a look's and the samples' time before that clock, and is the other way until then.
 */
static void r_command(const uint8_t *b, int blen, double t)
{
    int i = 2;

    while (i < blen - 3) {
        int64_t id, v, a[KS_ARGS] = { 0 };
        const KsCmdSlot *c;
        int n;

        if (!ks_get_vlq(b, blen - 3, &i, &id) || KS_ID(id) < 0 || KS_ID(id) >= KS_IDS || !R.k->cmd[KS_ID(id)].known) {
            return;
        }
        c = &R.k->cmd[KS_ID(id)];
        for (n = 0; n < c->nargs; n++) {
            if (c->type[n] == 's') {
                if (i >= blen - 3) {
                    return;
                }
                v = b[i];
                i += 1 + b[i];
            } else if (!ks_get_vlq(b, blen - 3, &i, &v)) {
                return;
            }
            if (c->to[n] >= 0) {
                a[c->to[n]] = v;
            }
        }
        if (!strcmp(c->name, "endstop_home") && a[0] >= 0 && a[0] < R.k->noid && R.k->oid[a[0]] && R.k->oid[a[0]]->kind == KO_ENDSTOP) {
            int pin = R.k->oid[a[0]]->u.es.pin, j;

            R.input[pin & 0xff] = !a[5];
            for (j = 0; j < R.npins; j++) {
                if (R.pins[j].pin == pin) {
                    R.pins[j--] = R.pins[--R.npins];
                }
            }
            for (j = 0; j < R.nrec && a[3]; j++) {
                const RMsg *m = &R.rec[j];

                if (m->which == KR_TRSYNC_STATE && m->t >= t && r_val(m, "oid") == a[6] && !r_val(m, "can_trigger")) {
                    if (r_val(m, "trigger_reason") == a[7] && R.npins < 4096) {
                        uint64_t at = ks_clock64(R.k, (uint32_t)r_val(m, "clock"));

                        /* (the nearest such clock to now is the right one: a homing lasts less than half the clock's round) */
                        /* closed a look's time and the samples' time before: seen no later than the recorded chip saw it */
                        R.pins[R.npins++] = (RPin){ at - (uint64_t)a[2] * (a[3] - 1) - (uint64_t)a[4] - 1, pin, !!a[5] };
                        if (R.verbose) {
                            printf("    at %.3f s (clock %.3f s): end switch on pin %d closes %.3f s on\n", t, R.k->now / R.k->freq, pin, (double)(int64_t)(at - R.k->now) / R.k->freq);
                        }
                    }
                    break;
                }
            }
        }
    }
}

/* first pass, a command to the chip: how long an analogue input's samples take */
static void r_peek_block(const uint8_t *b, int blen, double t)
{
    int i = 2;

    while (i < blen - 3) {
        int64_t id, v, a[KS_ARGS] = { 0 };
        const KsCmdSlot *c;
        int n;

        if (!ks_get_vlq(b, blen - 3, &i, &id) || KS_ID(id) < 0 || KS_ID(id) >= KS_IDS || !R.k->cmd[KS_ID(id)].known) {
            return;
        }
        c = &R.k->cmd[KS_ID(id)];
        for (n = 0; n < c->nargs; n++) {
            if (c->type[n] == 's') {
                if (i >= blen - 3) {
                    return;
                }
                v = b[i];
                i += 1 + b[i];
            } else if (!ks_get_vlq(b, blen - 3, &i, &v)) {
                return;
            }
            if (c->to[n] >= 0) {
                a[c->to[n]] = v;
            }
        }
        if (!strcmp(c->name, "query_analog_in") && a[0] >= 0 && a[0] < KS_OIDS && a[3] > 0) {
            R.adc_span[a[0]] = (uint32_t)a[2] * (a[3] - 1);
        }
    }
}

static int r_epoch;
static uint64_t r_last_clock;

static void r_host_block(const uint8_t *b, int blen, double t)
{
    uint64_t clock = r_clock_at(t, r_epoch);

    if (clock < r_last_clock) {
        clock = r_last_clock;
    }
    r_last_clock = clock;
    R.now_t = t;
    r_run(clock);
    r_command(b, blen, t);
    ksim_rx(R.k, b, blen, clock);
    if (R.restart) {
        R.restart = false;
        r_epoch++;
        r_last_clock = 0;
        R.npins = 0;
        memset(R.input, 0, sizeof(R.input));
        ksim_restart(R.k, 0);
        /* (the recorded answers go on in their order: they are counted over the whole recording) */
    }
}

/* ---- the comparison ---- */

static void r_differ(const char *fmt, ...)
{
    va_list ap;

    R.differences++;
    if (R.differences > 60) {
        return;
    }
    printf("  DIFFERS: ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

/* the n-th message of this number and oid in a list */
static const RMsg *r_nth(const RMsg *list, int count, int id, int oid, int n)
{
    int i;

    for (i = 0; i < count; i++) {
        if (list[i].id == id && (r_arg(&list[i], "oid") < 0 || r_val(&list[i], "oid") == oid) && n-- == 0) {
            return &list[i];
        }
    }
    return NULL;
}

static void r_compare(void)
{
    static const char *by_clock[] = { "analog_in_state", "stats", "trsync_state", "clock", "uptime", "buttons_state", "counter_state", "adxl345_data", NULL };
    static const char *not_played[] = { "result_read_pres_prtouch", "result_run_pres_prtouch", "result_run_step_prtouch", "result_deal_avgs_prtouch",
                                        "fan_status", "buttons_state", "adxl345_data", "adxl345_status", "debug_prtouch", "result_read_swap_prtouch",
                                        "counter_state", "endstop_state", "spi_transfer_response", "starting", NULL };
    int id, oid, i;

    printf("%-34s %9s %9s\n", "message", "recorded", "replayed");
    for (id = 0; id < KS_IDS; id++) {
        const RFmt *f = &R.fmt[id];
        int nr = 0, ns = 0;
        bool periodic = false, loose = false;

        if (!f->known) {
            continue;
        }
        for (i = 0; i < R.nrec; i++) {
            nr += KS_ID(R.rec[i].id) == id;
        }
        for (i = 0; i < R.nsim; i++) {
            ns += KS_ID(R.sim[i].id) == id;
        }
        if (!nr && !ns) {
            continue;
        }
        for (i = 0; by_clock[i]; i++) {
            periodic |= !strcmp(by_clock[i], f->name);
        }
        for (i = 0; not_played[i]; i++) {
            loose |= !strcmp(not_played[i], f->name);
        }
        loose |= f->name[0] == '#';     /* lines the firmware prints: its own business */
        printf("%-34s %9d %9d%s\n", f->name, nr, ns, loose ? "   (counted only: its part of the printer is not played)" : "");
        if (loose) {
            continue;
        }
        if (periodic ? abs(nr - ns) > 3 + nr / 50 : nr != ns) {
            r_differ("%s: %d recorded, %d replayed", f->name, nr, ns);
        }
        for (oid = 0; oid < KS_OIDS; oid++) {
            for (i = 0; ; i++) {
                const RMsg *a = r_nth(R.rec, R.nrec, id - KS_IDS / 2, oid, i), *b = r_nth(R.sim, R.nsim, id - KS_IDS / 2, oid, i);

                if (!a || !b) {
                    break;
                }
                if (!strcmp(f->name, "config") && r_val(a, "is_config")) {
                    if (r_val(b, "is_config") && ((uint32_t)r_val(a, "crc") != (uint32_t)r_val(b, "crc") || r_val(a, "move_count") != r_val(b, "move_count"))) {
                        r_differ("config: crc %u / move_count %d recorded, %u / %d replayed", (uint32_t)r_val(a, "crc"), (int)r_val(a, "move_count"),
                                 (uint32_t)r_val(b, "crc"), (int)r_val(b, "move_count"));
                    }
                } else if (!strcmp(f->name, "analog_in_state")) {
                    int64_t va = r_val(a, "value"), vb = r_val(b, "value");

                    if ((uint32_t)r_val(a, "next_clock") != (uint32_t)r_val(b, "next_clock")) {
                        r_differ("analog_in_state oid %d, report %d: next_clock %u recorded, %u replayed", oid, i, (uint32_t)r_val(a, "next_clock"), (uint32_t)r_val(b, "next_clock"));
                        break;
                    }
                    if (llabs(va - vb) * 100 > va + 100) {
                        r_differ("analog_in_state oid %d, report %d: value %d recorded, %d replayed", oid, i, (int)va, (int)vb);
                        break;
                    }
                } else if (!strcmp(f->name, "tmcuart_response")) {
                    if (a->dlen != b->dlen || memcmp(a->data, b->data, a->dlen)) {
                        r_differ("tmcuart_response oid %d, answer %d: other bytes", oid, i);
                        break;
                    }
                } else if (!strcmp(f->name, "trsync_state") && !r_val(a, "can_trigger")) {
                    /* (the reports while it can still trigger are by the clock: counted above) */
                } else if (!strcmp(f->name, "stepper_position")) {
                    if (llabs(r_val(a, "pos") - r_val(b, "pos")) > 160) {
                        r_differ("stepper_position oid %d, answer %d (at %.3f s): %d recorded, %d replayed", oid, i, a->t, (int)r_val(a, "pos"), (int)r_val(b, "pos"));
                    }
                } else if (!strcmp(f->name, "identify_response")) {
                    if (r_val(a, "offset") != r_val(b, "offset")) {
                        r_differ("identify_response %d: offset %d recorded, %d replayed", i, (int)r_val(a, "offset"), (int)r_val(b, "offset"));
                        break;
                    }
                }
            }
            if (r_arg(&(RMsg){ .id = id - KS_IDS / 2 }, "oid") < 0) {
                break;
            }
        }
    }
    for (i = 0; R.verbose && i < R.nrec + R.nsim; i++) {
        const RMsg *m = i < R.nrec ? &R.rec[i] : &R.sim[i - R.nrec];

        if (m->which == KR_TRSYNC_STATE && !r_val(m, "can_trigger")) {
            printf("    %s at %.3f s: trsync %d reason %d clock %u\n", i < R.nrec ? "recorded" : "replayed", m->t, (int)r_val(m, "oid"), (int)r_val(m, "trigger_reason"), (uint32_t)r_val(m, "clock"));
        }
    }
    /* the triggers, in their order for each trsync: the reason, and the clock within 2 ms */
    for (oid = 0; oid < KS_OIDS; oid++) {
        int na = 0, nb = 0;

        for (;;) {
            const RMsg *a = NULL, *b = NULL;

            for (; na < R.nrec && !a; na++) {
                if (R.rec[na].which == KR_TRSYNC_STATE && r_val(&R.rec[na], "oid") == oid && !r_val(&R.rec[na], "can_trigger") && r_val(&R.rec[na], "clock")) {
                    a = &R.rec[na];
                }
            }
            for (; nb < R.nsim && !b; nb++) {
                if (R.sim[nb].which == KR_TRSYNC_STATE && r_val(&R.sim[nb], "oid") == oid && !r_val(&R.sim[nb], "can_trigger") && r_val(&R.sim[nb], "clock")) {
                    b = &R.sim[nb];
                }
            }
            if (!a && !b) {
                break;
            }
            if (!a || !b) {
                r_differ("trsync %d: a trigger %s only (at %.3f s)", oid, a ? "recorded" : "replayed", a ? a->t : b->t);
                break;
            }
            if (r_val(a, "trigger_reason") != r_val(b, "trigger_reason")) {
                r_differ("trsync %d at %.3f s: reason %d recorded, %d replayed", oid, a->t, (int)r_val(a, "trigger_reason"), (int)r_val(b, "trigger_reason"));
            } else if (fabs((double)(int32_t)((uint32_t)r_val(a, "clock") - (uint32_t)r_val(b, "clock"))) > R.k->freq * 0.002) {
                r_differ("trsync %d at %.3f s: its trigger %.3f ms apart", oid, a->t, (int32_t)((uint32_t)r_val(a, "clock") - (uint32_t)r_val(b, "clock")) * 1000.0 / R.k->freq);
            }
        }
    }
}

static char *r_read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *buf;

    if (!f) {
        fprintf(stderr, "%s: %s\n", path, strerror(errno));
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc(*len + 1);
    *len = fread(buf, 1, *len, f);
    buf[*len] = 0;
    fclose(f);
    return buf;
}

int main(int argc, char **argv)
{
    static const uint8_t blob[32768];    /* identify's data is the firmware's: not what is compared (its offsets are) */
    KsHw hw = { NULL, r_send, r_wake_at, r_pin_out, r_pin_input, r_pin_in, r_adc, r_tmc, NULL, r_gauge, NULL, r_restart, r_say };
    uint8_t buf[2][8192];
    int len[2] = { 0, 0 }, pass, moves = 1024, blob_len = sizeof(blob);
    size_t dict_len, tap_len;
    char *dict, *tap, *line, *more;
    int added;

    if (argc < 3) {
        fprintf(stderr, "usage: %s DICTIONARY.json tap-CHIP.log [-v]\n", argv[0]);
        return 2;
    }
    R.verbose = argc > 3 && !strcmp(argv[3], "-v");
    dict = r_read_file(argv[1], &dict_len);
    tap = r_read_file(argv[2], &tap_len);
    {
        KsJson j = { .p = dict, .end = dict + dict_len, .leaf = r_fmt_leaf };

        ks_json_value(&j, 0, -1);
    }
    more = ks_dict_augment(dict, dict_len, "replayed", &added);
    R.k = ksim_new(&hw, "replayed", more ? more : dict, strlen(more ? more : dict), blob, blob_len, moves);
    if (!R.k) {
        fprintf(stderr, "%s: not a Klipper dictionary\n", argv[1]);
        return 2;
    }
    R.wake = UINT64_MAX;
    /* first what the recorded chip said (its clock among it), then the commands into the simulated one */
    for (pass = 0; pass < 2; pass++) {
        char *copy = strdup(tap), *save = NULL;

        len[0] = len[1] = 0;
        if (pass) {
            int i;

            r_build_map();
            /* the recorded chip's own count of moves and how much of the dictionary it holds are its build's: taken over */
            for (i = 0; i < R.nrec; i++) {
                if (R.rec[i].which == KR_CONFIG && r_val(&R.rec[i], "is_config")) {
                    R.k->move_count_fw = r_val(&R.rec[i], "move_count");
                }
            }
            for (i = 0; i < R.nrec; i++) {
                if (R.rec[i].which == KR_IDENTIFY && !R.rec[i].dlen) {
                    R.k->blob_len = r_val(&R.rec[i], "offset") < blob_len ? r_val(&R.rec[i], "offset") : blob_len;
                    break;
                }
            }
            ksim_restart(R.k, 0);
        }
        for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            double t = atof(line);
            char *mark = strchr(line, ' '), *hex;
            int d;

            if (!mark || (mark[1] != '<' && mark[1] != '>')) {
                continue;
            }
            d = mark[1] == '>';
            if (d != pass && !(d && !pass)) {
                continue;
            }
            for (hex = mark + 3; hex[0] && hex[1] && len[d] < (int)sizeof(buf[d]); hex += 2) {
                char two[3] = { hex[0], hex[1], 0 };

                buf[d][len[d]++] = strtol(two, NULL, 16);
            }
            r_blocks(buf[d], &len[d], t, !d ? r_rec_block : pass ? r_host_block : r_peek_block);
        }
        free(copy);
    }
    r_run(r_last_clock + (uint64_t)(R.k->freq / 10));      /* what was still on its way out when the recording ended */
    r_compare();
    printf("%d commands replayed, %d messages recorded, %d replayed, %d too late for the simulated chip%s%s\n", (int)R.k->commands, R.nrec, R.nsim,
           (int)R.k->too_close, R.k->shutdown ? "; the simulated chip stopped: " : "", R.k->shutdown ? R.k->error : "");
    if (R.k->shutdown) {
        R.differences++;
    }
    printf(R.differences ? "NOT equivalent: %d differences\n" : "equivalent\n", R.differences);
    return R.differences != 0;
}
