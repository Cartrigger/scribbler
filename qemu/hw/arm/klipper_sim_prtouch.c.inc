/*
 * Creality's nozzle-pressure probe ("prtouch_v2") as its firmware side behaves, for a
 * simulated chip (klipper_sim.c.inc includes this).
 *
 * The probe is two halves on two chips joined by one wire, the "swap" line:
 *   - the gauges' half (the K1's bed chip): strain gauges' converters (HX711) read as they
 *     become ready, the last 32 readings kept with their times; while a probing runs each
 *     reading is tested for "the nozzle has touched", and when enough gauges say so the swap
 *     line is raised and the 32 readings are sent, two a message;
 *   - the motor's half (the mainboard's chip): Z stepped by the chip itself at a steady rate
 *     (after a short run-up), every so many steps the time and the count of steps left kept,
 *     32 of them; when the swap line rises - or the steps run out - it stops and sends those.
 * Klipper's side (Creality's compiled module) fits the two records together by the moment of
 * the trigger, which both chips saw on the wire.
 *
 * Times are the probe's own ticks: sys_time_duty microseconds each (100), kept to whole
 * milliseconds, counted from the chip's start.
 *
 * "Touched", a gauge at a time, on its readings less its resting value, smoothed
 * (new = k1 * reading + (1 - k1) * last, k1 in thousandths: tri_lftr_k1):
 *   the last three are above max_hold, half of it and a third of it; or
 *   the record is full, the last three rise, every earlier one is below all three, and the
 *   last is at least min_hold.
 * Learnt from the firmware's compiled object and from the lines of emulated chips; the
 * firmware's filter also cuts spikes (tri_hftr_cut), which is not modelled: the simulated
 * gauges have none.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define KS_PR_VERSION   307             /* what this firmware's probe code says of itself in its debug lines */
#define KS_PR_RING      32

static uint32_t ks_pr_tick(KSim *k, uint32_t tick_ticks)
{
    /* whole milliseconds, in ticks of sys_time_duty microseconds */
    uint64_t ms = (uint64_t)(k->now / (k->freq / 1000));
    uint64_t per_ms = (uint64_t)(k->freq / 1000) / (tick_ticks ? tick_ticks : 1);

    return (uint32_t)(ms * (per_ms ? per_ms : 1));
}

static void ks_pr_debug(KSim *k, int oid, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5)
{
    if (k->rsp[KR_DEBUG_PRTOUCH].have) {
        KS_SEND(k, KR_DEBUG_PRTOUCH, oid, KS_PR_VERSION, oid, a1, a2, a3, a4, a5);
    }
}

/* ---- the gauges' half ---- */

static bool ks_pres_take(KSim *k, KsObj *o, int32_t v[4])
{
    int i;

    if (!k->hw.gauge) {
        return false;
    }
    for (i = 0; i < o->u.pres.n; i++) {
        if (!k->hw.gauge(k->hw.opaque, o->u.pres.clk[i], o->u.pres.sda[i], NULL)) {
            return false;               /* all are read together, when the last is ready */
        }
    }
    memset(v, 0, 4 * sizeof(v[0]));
    for (i = 0; i < o->u.pres.n; i++) {
        k->hw.gauge(k->hw.opaque, o->u.pres.clk[i], o->u.pres.sda[i], &v[i]);
    }
    return true;
}

static void ks_pres_swap(KSim *k, KsObj *o, int level)
{
    k->hw.pin_out(k->hw.opaque, o->u.pres.swap_pin, level);
}

static void ks_pres_stop(KSim *k, KsObj *o)
{
    o->u.pres.run = o->u.pres.sending = false;
    o->u.pres.read_left = o->u.pres.avg_left = 0;
    ks_timer_del(k, &o->tm);
    ks_timer_del(k, &o->tm2);
}

/* how many gauges say "touched" (and which, in tri_chs) */
static int ks_pres_touched(KsObj *o)
{
    int ch, i, n = 0;
    double k1 = o->u.pres.lftr_k1 > 0 && o->u.pres.lftr_k1 <= 1000 ? o->u.pres.lftr_k1 / 1000.0 : 1;

    o->u.pres.tri_chs = 0;
    if (o->u.pres.ring_n < 3) {
        return 0;
    }
    for (ch = 0; ch < o->u.pres.n; ch++) {
        double f[KS_PR_RING], sign = o->u.pres.tri_dir ? -1 : 1;
        int len = o->u.pres.ring_n < KS_PR_RING ? o->u.pres.ring_n : KS_PR_RING;
        bool hit;

        for (i = 0; i < len; i++) {
            double x = sign * o->u.pres.ring[(o->u.pres.ring_n - len + i) % KS_PR_RING][ch];

            f[i] = i ? k1 * x + (1 - k1) * f[i - 1] : x;
        }
        hit = f[len - 1] > o->u.pres.max_hold && f[len - 2] > o->u.pres.max_hold / 2 && f[len - 3] > o->u.pres.max_hold / 3;
        if (!hit && len == KS_PR_RING && f[len - 1] > f[len - 2] && f[len - 2] > f[len - 3] && f[len - 1] >= o->u.pres.min_hold) {
            hit = true;
            for (i = 0; i < len - 3; i++) {
                hit = hit && f[i] < f[len - 3];
            }
        }
        if (hit) {
            o->u.pres.tri_chs |= 1 << ch;
            n++;
        }
    }
    return n;
}

static void ks_pres_send_pair(KSim *k, KsObj *o, int which, int index)
{
    int64_t v[15] = { o->oid, index, o->u.pres.tri_time, o->u.pres.tri_chs, o->u.pres.buf_cnt };
    int len = o->u.pres.ring_n < KS_PR_RING ? o->u.pres.ring_n : KS_PR_RING, i, c;

    for (i = 0; i < 2; i++) {
        int at = (o->u.pres.ring_n - len + index + i) % KS_PR_RING;

        if (index + i < len) {
            v[5 + 5 * i] = o->u.pres.ring_tick[at];
            for (c = 0; c < 4; c++) {
                v[6 + 5 * i + c] = o->u.pres.ring[at][c];
            }
        }
    }
    ks_send(k, which, v, NULL, 0);
}

/* every millisecond while something is wanted of the gauges */
static void ks_pres_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    int32_t v[4];
    int i;

    if (!o->u.pres.run && !o->u.pres.read_left && !o->u.pres.avg_left) {
        return;
    }
    ks_timer_set(k, tm, tm->t + ks_us(k, 1000));
    if (!ks_pres_take(k, o, v)) {
        return;
    }
    if (o->u.pres.avg_left) {
        for (i = 0; i < 4; i++) {
            o->u.pres.avg_sum[i] += v[i];
        }
        o->u.pres.avg_n++;
        if (!--o->u.pres.avg_left) {
            for (i = 0; i < 4; i++) {
                o->u.pres.base[i] = o->u.pres.avg_sum[i] / o->u.pres.avg_n;
            }
            KS_SEND(k, KR_DEAL_AVGS, o->oid, o->u.pres.base[0], o->u.pres.base[1], o->u.pres.base[2], o->u.pres.base[3]);
            ks_release(k);
        }
        return;
    }
    for (i = 0; i < 4; i++) {
        v[i] -= o->u.pres.base[i];
    }
    if (o->u.pres.read_left) {
        KS_SEND(k, KR_READ_PRES, o->oid, ks_pr_tick(k, o->u.pres.tick_ticks), v[0], v[1], v[2], v[3]);
        o->u.pres.read_left--;
        return;
    }
    /* a probing runs */
    memcpy(o->u.pres.ring[o->u.pres.ring_n % KS_PR_RING], v, sizeof(v));
    o->u.pres.ring_tick[o->u.pres.ring_n % KS_PR_RING] = ks_pr_tick(k, o->u.pres.tick_ticks);
    o->u.pres.ring_n++;
    o->u.pres.buf_cnt++;
    if (ks_pres_touched(o) >= (o->u.pres.need_cnt ? o->u.pres.need_cnt : 1)) {
        o->u.pres.run = false;
        o->u.pres.tri_time = ks_pr_tick(k, o->u.pres.tick_ticks);
        ks_pres_swap(k, o, 1);
        /* the record goes out two readings a message, send_ms apart */
        o->u.pres.sending = true;
        o->u.pres.send_at = 0;
        ks_timer_set(k, &o->tm2, k->now + ks_us(k, 1000.0 * (o->u.pres.send_ms ? o->u.pres.send_ms : 1)));
    }
}

static void ks_pres_send_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    if (!o->u.pres.sending) {
        return;
    }
    ks_pres_send_pair(k, o, KR_RUN_PRES, o->u.pres.send_at);
    o->u.pres.send_at += 2;
    if (o->u.pres.send_at >= KS_PR_RING) {
        o->u.pres.sending = false;
        return;
    }
    ks_timer_set(k, tm, tm->t + ks_us(k, 1000.0 * (o->u.pres.send_ms ? o->u.pres.send_ms : 1)));
}

static void ks_config_pres_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_PRES);

    if (!o) {
        return;
    }
    if (a[1]) {
        /* gauges on analogue inputs (the CR-10 SE's): another reading and another test */
        ks_no_model(k, "config_pres_prtouch use_adc=1");
        return;
    }
    if (a[2] < 1 || a[2] > 4) {
        ks_shutdown(k, "Max of 4 hx711");
        return;
    }
    o->tm.fn = ks_pres_event;
    o->tm2.fn = ks_pres_send_event;
    o->u.pres.n = a[2];
    o->u.pres.swap_pin = a[3];
    o->u.pres.tick_ticks = ks_us(k, a[4] ? a[4] : 100);
    ks_pres_swap(k, o, 0);
    ks_pr_debug(k, o->oid, a[1], a[2], a[3], a[4], 40);
}

static void ks_add_pres_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_PRES);

    if (!o) {
        return;
    }
    if (a[1] < 0 || a[1] >= o->u.pres.n) {
        ks_shutdown(k, "Set hx711 past maximum count");
        return;
    }
    o->u.pres.clk[a[1]] = a[2];
    o->u.pres.sda[a[1]] = a[3];
    k->hw.pin_out(k->hw.opaque, a[2], 0);
    k->hw.pin_input(k->hw.opaque, a[3], 0);
    ks_pr_debug(k, o->oid, a[1], a[2], a[3], 0, 0);
}

static void ks_write_swap_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_PRES);

    if (o) {
        ks_pres_swap(k, o, !!a[1]);
        ks_pr_debug(k, o->oid, a[1], 0, 0, 0, 0);
        KS_SEND(k, KR_WRITE_SWAP, o->oid);
    }
}

static void ks_pres_arm(KSim *k, KsObj *o)
{
    if (!o->tm.at) {
        ks_timer_set(k, &o->tm, k->now + ks_us(k, 1000));
    }
}

/* the resting values: the mean of base_cnt readings, which every later reading is taken against */
static void ks_deal_avgs_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_PRES);

    if (!o) {
        return;
    }
    ks_pr_debug(k, o->oid, a[1], 0, 0, 0, 0);
    /* the firmware reads its gauges there and then and comes back with the answer: the line waits */
    ks_hold(k);
    memset(o->u.pres.avg_sum, 0, sizeof(o->u.pres.avg_sum));
    o->u.pres.avg_n = 0;
    o->u.pres.avg_left = a[1] > 0 ? a[1] : 1;
    ks_pres_arm(k, o);
}

/* cnt readings sent as they come (0: no more) */
static void ks_read_pres_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_PRES);

    if (!o) {
        return;
    }
    o->u.pres.read_left = a[2];
    if (a[2]) {
        ks_pr_debug(k, o->oid, a[1], a[2], 0, 0, 0);
        ks_pres_arm(k, o);
    }
}

static void ks_start_pres_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_PRES);

    if (!o) {
        return;
    }
    ks_pr_debug(k, o->oid, a[1], a[2], a[3], a[4], a[5]);
    o->u.pres.sending = false;
    ks_timer_del(k, &o->tm2);
    if (!a[2]) {
        /* acq_ms 0: the probing is over */
        o->u.pres.run = false;
        ks_pres_swap(k, o, 0);
        return;
    }
    o->u.pres.tri_dir = a[1];
    o->u.pres.send_ms = a[3];
    o->u.pres.need_cnt = a[4];
    o->u.pres.hftr_cut = a[5];
    o->u.pres.lftr_k1 = a[6];
    o->u.pres.min_hold = a[7];
    o->u.pres.max_hold = a[8];
    o->u.pres.ring_n = 0;
    o->u.pres.buf_cnt = 0;
    o->u.pres.tri_time = 0;
    o->u.pres.tri_chs = 0;
    o->u.pres.run = true;
    ks_pres_swap(k, o, 0);
    ks_pres_arm(k, o);
}

static void ks_manual_get_pres(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_PRES);

    if (o && a[1] >= 0 && a[1] < KS_PR_RING) {
        ks_pres_send_pair(k, o, KR_MANUAL_PRES, a[1]);
    }
}

/* ---- the motor's half ---- */

static void ks_zs_stop(KSim *k, KsObj *o)
{
    o->u.zs.run = o->u.zs.sending = false;
    ks_timer_del(k, &o->tm);
    ks_timer_del(k, &o->tm2);
}

static void ks_zs_note(KSim *k, KsObj *o)
{
    o->u.zs.ring_tick[o->u.zs.ring_n % KS_PR_RING] = ks_pr_tick(k, o->u.zs.tick_ticks);
    o->u.zs.ring_step[o->u.zs.ring_n % KS_PR_RING] = o->u.zs.step_cnt - o->u.zs.done;
    o->u.zs.ring_n++;
}

static void ks_zs_send_four(KSim *k, KsObj *o, int which, int index)
{
    int64_t v[11] = { o->oid, index, o->u.zs.tri_time };
    int len = o->u.zs.ring_n < KS_PR_RING ? o->u.zs.ring_n : KS_PR_RING, i;

    for (i = 0; i < 4; i++) {
        int at = (o->u.zs.ring_n - len + index + i) % KS_PR_RING;

        if (index + i < len) {
            v[3 + i] = o->u.zs.ring_tick[at];
            v[7 + i] = o->u.zs.ring_step[at];
        }
    }
    ks_send(k, which, v, NULL, 0);
}

static void ks_zs_finish(KSim *k, KsObj *o)
{
    o->u.zs.run = false;
    o->u.zs.tri_time = ks_pr_tick(k, o->u.zs.tick_ticks);
    ks_zs_note(k, o);
    o->u.zs.sending = true;
    o->u.zs.send_at = 0;
    ks_timer_set(k, &o->tm2, k->now + ks_us(k, 1000.0 * (o->u.zs.send_ms ? o->u.zs.send_ms : 1)));
}

/* a step: the swap line first - raised by the gauges' chip, the motor stops there */
static void ks_zs_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    int i;

    if (!o->u.zs.run) {
        return;
    }
    if (k->hw.pin_in(k->hw.opaque, o->u.zs.swap_pin) || o->u.zs.done >= o->u.zs.step_cnt) {
        ks_zs_finish(k, o);
        return;
    }
    /* a whole pulse a step: two edges, which the drivers here count as two microsteps (Klipper's own steps are an edge each) */
    for (i = 0; i < o->u.zs.n; i++) {
        ks_pin_out(k, o->u.zs.step[i], !k->pin_level[o->u.zs.step[i] & 0xff]);
        ks_pin_out(k, o->u.zs.step[i], !k->pin_level[o->u.zs.step[i] & 0xff]);
    }
    o->u.zs.done++;
    k->steps++;
    if (o->u.zs.duty && o->u.zs.done % o->u.zs.duty == 0) {
        ks_zs_note(k, o);
    }
    /* the run-up: from low_spd_nul times the step's time down to it, over acc_ctl_cnt steps */
    if (o->u.zs.done < o->u.zs.acc_cnt && o->u.zs.low_spd_nul > 1) {
        o->u.zs.cur_us = o->u.zs.step_us + (uint64_t)o->u.zs.step_us * (o->u.zs.low_spd_nul - 1) * (o->u.zs.acc_cnt - o->u.zs.done) / o->u.zs.acc_cnt;
    } else {
        o->u.zs.cur_us = o->u.zs.step_us;
    }
    ks_timer_set(k, tm, tm->t + ks_us(k, o->u.zs.cur_us));
}

static void ks_zs_send_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    if (!o->u.zs.sending) {
        return;
    }
    ks_zs_send_four(k, o, KR_RUN_STEP, o->u.zs.send_at);
    o->u.zs.send_at += 4;
    if (o->u.zs.send_at >= KS_PR_RING) {
        o->u.zs.sending = false;
        return;
    }
    ks_timer_set(k, tm, tm->t + ks_us(k, 1000.0 * (o->u.zs.send_ms ? o->u.zs.send_ms : 1)));
}

static void ks_config_step_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_ZSTEP);

    if (!o) {
        return;
    }
    if (a[1] < 1 || a[1] > 4) {
        ks_shutdown(k, "Max of 4 Z AXIS");
        return;
    }
    o->tm.fn = ks_zs_event;
    o->tm2.fn = ks_zs_send_event;
    o->u.zs.n = a[1];
    o->u.zs.swap_pin = a[2];
    o->u.zs.tick_ticks = ks_us(k, a[3] ? a[3] : 100);
    k->hw.pin_input(k->hw.opaque, a[2], 0);
    ks_pr_debug(k, o->oid, a[1], a[2], a[3], 0, 0);
}

static void ks_add_step_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ZSTEP);

    if (!o) {
        return;
    }
    if (a[1] < 0 || a[1] >= o->u.zs.n) {
        ks_shutdown(k, "Set direct z ctl maximum count");
        return;
    }
    o->u.zs.dir[a[1]] = a[2];
    o->u.zs.step[a[1]] = a[3];
    o->u.zs.dir_inv[a[1]] = !!a[4];
    o->u.zs.step_inv[a[1]] = !!a[5];
    ks_pr_debug(k, o->oid, a[1], a[2], a[3], a[4], a[5]);
}

static void ks_read_swap_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ZSTEP);

    if (o) {
        KS_SEND(k, KR_READ_SWAP, o->oid, !!k->hw.pin_in(k->hw.opaque, o->u.zs.swap_pin));
        ks_pr_debug(k, o->oid, 0, 0, 0, 0, 0);
    }
}

static void ks_start_step_prtouch(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ZSTEP);
    int i;

    if (!o) {
        return;
    }
    ks_pr_debug(k, o->oid, a[1], a[2], a[3], a[4], a[5]);
    ks_zs_stop(k, o);
    if (!a[3] || !a[4]) {
        return;                         /* no steps: the probing is over */
    }
    o->u.zs.dir_now = !!a[1];
    o->u.zs.send_ms = a[2];
    o->u.zs.step_cnt = a[3];
    o->u.zs.step_us = a[4];
    o->u.zs.acc_cnt = a[5];
    o->u.zs.low_spd_nul = a[6];
    o->u.zs.duty = a[7];
    o->u.zs.done = 0;
    o->u.zs.ring_n = 0;
    o->u.zs.tri_time = 0;
    o->u.zs.run = true;
    for (i = 0; i < o->u.zs.n; i++) {
        ks_pin_out(k, o->u.zs.dir[i], o->u.zs.dir_now ^ o->u.zs.dir_inv[i]);
    }
    ks_timer_set(k, &o->tm, k->now + ks_us(k, (double)o->u.zs.step_us * (o->u.zs.low_spd_nul ? o->u.zs.low_spd_nul : 1)));
}

static void ks_manual_get_steps(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ZSTEP);

    if (o && a[1] >= 0 && a[1] < KS_PR_RING) {
        ks_zs_send_four(k, o, KR_MANUAL_STEPS, a[1]);
    }
}

#define KS_PRTOUCH_COMMANDS \
    { "config_pres_prtouch", "oid use_adc pres_cnt swap_pin sys_time_duty", ks_config_pres_prtouch }, \
    { "add_pres_prtouch", "oid index clk_pin sda_pin", ks_add_pres_prtouch }, \
    { "write_swap_prtouch", "oid sta", ks_write_swap_prtouch }, \
    { "deal_avgs_prtouch", "oid base_cnt", ks_deal_avgs_prtouch }, \
    { "read_pres_prtouch", "oid acq_ms cnt", ks_read_pres_prtouch }, \
    { "start_pres_prtouch", "oid tri_dir acq_ms send_ms need_cnt tri_hftr_cut tri_lftr_k1 min_hold max_hold", ks_start_pres_prtouch }, \
    { "manual_get_pres", "oid index", ks_manual_get_pres }, \
    { "config_step_prtouch", "oid step_cnt swap_pin sys_time_duty", ks_config_step_prtouch }, \
    { "add_step_prtouch", "oid index dir_pin step_pin dir_invert step_invert", ks_add_step_prtouch }, \
    { "read_swap_prtouch", "oid", ks_read_swap_prtouch }, \
    { "start_step_prtouch", "oid dir send_ms step_cnt step_us acc_ctl_cnt low_spd_nul send_step_duty auto_rtn", ks_start_step_prtouch }, \
    { "manual_get_steps", "oid index", ks_manual_get_steps },
