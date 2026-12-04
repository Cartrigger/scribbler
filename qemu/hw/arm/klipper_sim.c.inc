/*
 * A simulated controller chip: Klipper's microcontroller protocol spoken by a model of our
 * own, in place of the chip's firmware running in an emulated processor.
 *
 * The engine below knows nothing of the emulator: it is given the bytes that come down the
 * chip's serial line and the chip's clock, and through KsHw it sends bytes back, sets and
 * reads pins, reads the converter, talks to what hangs on the chip's buses, and asks to be
 * woken.  printer_boards.c gives it the simulated printer (klipper_sim_board.c.inc); the test
 * at the end of this file gives it a made-up one:
 *     cc -DKLIPPER_SIM_TEST -x c -o t klipper_sim.c.inc -lm && ./t
 *
 * Written from Klipper's protocol documentation (docs/Protocol.md, docs/MCU_Commands.md) and
 * from what the emulated chips say on their lines; no code of Klipper's is in here.
 * Creality's additions (their fan check, their nozzle-pressure probe) are modelled from what
 * their firmware does on the line.
 *
 * The dictionary - commands, their numbers and arguments, the constants - is the firmware's
 * own, given as its JSON text: a command is modelled when its name and its arguments are the
 * ones a handler here knows.  A command that is not stops the chip with an error that says so.
 *
 * Time.  Everything the firmware would do at a clock - a step, an output's edge, a look at a
 * switch, a reading - is a timer in one heap ordered by clock.  ksim_run(now) runs all that
 * are due, each at its own clock, in order: a late call moves nothing.  Clocks are 64 bits
 * here and 32 on the line.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#if defined(KLIPPER_SIM_TEST) || defined(KLIPPER_SIM_REPLAY)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <math.h>
#endif

#define KS_ARGS         20
#define KS_IDS          256             /* message numbers on the line: 0 to 127 in one byte, the rest in two */
#define KS_ID(id)       ((id) + KS_IDS / 2)
#define KS_OIDS         128
#define KS_BLOCK_MAX    64
#define KS_NAME         48

typedef struct KSim KSim;

typedef struct KsHw {
    void *opaque;
    void (*send)(void *o, const uint8_t *buf, int len);        /* bytes to the printer's computer */
    void (*wake_at)(void *o, uint64_t clock);                  /* call ksim_run() when the chip's clock is there; UINT64_MAX: nothing waits */
    void (*pin_out)(void *o, int pin, int level);              /* drive a pin */
    void (*pin_input)(void *o, int pin, int pull);             /* make it an input; pull 1 up, 0 none */
    int (*pin_in)(void *o, int pin);                           /* its level */
    unsigned (*adc)(void *o, int pin);                         /* a reading, 0 to ADC_MAX */
    /* a datagram to the stepper driver on these pins; the answer's 8 bytes if it is a read that is answered (returns 8), else 0 */
    int (*tmc)(void *o, int tx_pin, int rx_pin, const uint8_t *msg, int len, uint8_t answer[8]);
    /* bytes to the device selected by cs_pin (-1: none) on an SPI bus; what comes back; false: nothing there (reads as 0xff) */
    bool (*spi)(void *o, int cs_pin, const uint8_t *out, uint8_t *in, int len);
    /* an HX711 on these pins: true and its conversion if one is ready (it then starts the next) */
    bool (*gauge)(void *o, int clk_pin, int data_pin, int32_t *value);
    void (*leds)(void *o, int pin, const uint8_t *data, int len);  /* a light strip's bytes, as sent */
    void (*restart)(void *o);                                  /* the chip resets itself: ksim_restart() soon */
    void (*say)(void *o, const char *text);                    /* for the chip's log */
} KsHw;

typedef struct KsTimer KsTimer;
struct KsTimer {
    uint64_t t;
    void (*fn)(KSim *k, KsTimer *tm);
    void *obj;
    int at;                             /* place in the heap + 1; 0: not waiting */
};

typedef void KsHandler(KSim *k, const int64_t *a, const uint8_t *data, int dlen);

typedef struct KsCmdSlot {
    KsHandler *fn;                      /* NULL: no model */
    uint8_t known, nargs, flags;        /* known: the dictionary has this number */
    char type[KS_ARGS];                 /* 'v' or 's' */
    int8_t to[KS_ARGS];                 /* each argument's place in the handler's list */
    char name[KS_NAME];
} KsCmdSlot;

typedef struct KsRspSlot {
    bool have;
    int id;
    uint8_t nargs;
    char type[KS_ARGS];
    int8_t from[KS_ARGS];               /* each argument on the line: which of the engine's */
} KsRspSlot;

enum { KS_IN_SHUTDOWN = 1 };

/* the responses the engine sends, by name and by its own order of their arguments ('*': bytes) */
enum {
    KR_IDENTIFY, KR_UPTIME, KR_CLOCK, KR_CONFIG, KR_PONG, KR_STARTING, KR_SHUTDOWN, KR_IS_SHUTDOWN, KR_STATS,
    KR_STEPPER_POSITION, KR_ENDSTOP_STATE, KR_TRSYNC_STATE, KR_ANALOG_IN_STATE, KR_TMCUART, KR_SPI_TRANSFER,
    KR_ADXL_DATA, KR_ADXL_STATUS, KR_BUTTONS_STATE, KR_COUNTER_STATE, KR_NEOPIXEL_RESULT, KR_FAN_STATUS,
    KR_DEBUG_PRTOUCH, KR_WRITE_SWAP, KR_READ_SWAP, KR_DEAL_AVGS, KR_READ_PRES, KR_RUN_PRES, KR_RUN_STEP,
    KR_MANUAL_PRES, KR_MANUAL_STEPS,
    KR_N
};
static const struct { const char *name, *args; } ks_rsps[KR_N] = {
    [KR_IDENTIFY] = { "identify_response", "offset data*" },
    [KR_UPTIME] = { "uptime", "high clock" },
    [KR_CLOCK] = { "clock", "clock" },
    [KR_CONFIG] = { "config", "is_config crc is_shutdown move_count" },
    [KR_PONG] = { "pong", "data*" },
    [KR_STARTING] = { "starting", "" },
    [KR_SHUTDOWN] = { "shutdown", "clock static_string_id" },
    [KR_IS_SHUTDOWN] = { "is_shutdown", "static_string_id" },
    [KR_STATS] = { "stats", "count sum sumsq" },
    [KR_STEPPER_POSITION] = { "stepper_position", "oid pos" },
    [KR_ENDSTOP_STATE] = { "endstop_state", "oid homing next_clock pin_value" },
    [KR_TRSYNC_STATE] = { "trsync_state", "oid can_trigger trigger_reason clock" },
    [KR_ANALOG_IN_STATE] = { "analog_in_state", "oid next_clock value" },
    [KR_TMCUART] = { "tmcuart_response", "oid read*" },
    [KR_SPI_TRANSFER] = { "spi_transfer_response", "oid response*" },
    [KR_ADXL_DATA] = { "adxl345_data", "oid sequence data*" },
    [KR_ADXL_STATUS] = { "adxl345_status", "oid clock query_ticks next_sequence buffered fifo limit_count" },
    [KR_BUTTONS_STATE] = { "buttons_state", "oid ack_count state*" },
    [KR_COUNTER_STATE] = { "counter_state", "oid next_clock count count_clock" },
    [KR_NEOPIXEL_RESULT] = { "neopixel_result", "oid success" },
    [KR_FAN_STATUS] = { "fan_status", "oid fan0_speed fan1_speed fan2_speed fan3_speed fan4_speed" },
    [KR_DEBUG_PRTOUCH] = { "debug_prtouch", "oid version arg[0] arg[1] arg[2] arg[3] arg[4] arg[5]" },
    [KR_WRITE_SWAP] = { "resault_write_swap_prtouch", "oid" },
    [KR_READ_SWAP] = { "result_read_swap_prtouch", "oid sta" },
    [KR_DEAL_AVGS] = { "result_deal_avgs_prtouch", "oid ch0 ch1 ch2 ch3" },
    [KR_READ_PRES] = { "result_read_pres_prtouch", "oid tick ch0 ch1 ch2 ch3" },
    [KR_RUN_PRES] = { "result_run_pres_prtouch", "oid index tri_time tri_chs buf_cnt tick_0 ch0_0 ch1_0 ch2_0 ch3_0 tick_1 ch0_1 ch1_1 ch2_1 ch3_1" },
    [KR_RUN_STEP] = { "result_run_step_prtouch", "oid index tri_time tick0 tick1 tick2 tick3 step0 step1 step2 step3" },
    [KR_MANUAL_PRES] = { "resault_manual_get_pres", "oid index tri_time tri_chs buf_cnt tick_0 ch0_0 ch1_0 ch2_0 ch3_0 tick_1 ch0_1 ch1_1 ch2_1 ch3_1" },
    [KR_MANUAL_STEPS] = { "result_manual_get_steps", "oid index tri_time tick0 tick1 tick2 tick3 step0 step1 step2 step3" },
};

/* ---- what an oid can be ---- */

enum { KO_NONE, KO_DIGITAL_OUT, KO_STEPPER, KO_ENDSTOP, KO_TRSYNC, KO_ANALOG_IN, KO_TMCUART, KO_SPI, KO_ADXL,
       KO_BUTTONS, KO_COUNTER, KO_NEOPIXEL, KO_FANCHECK, KO_PRES, KO_ZSTEP };

typedef struct KsQueued {               /* a queue_digital_out not yet begun */
    uint64_t clock;
    uint32_t on_ticks;
} KsQueued;

typedef struct KsMove {
    uint32_t interval;
    int32_t add;
    uint16_t count;
    uint8_t dir;
} KsMove;

typedef struct KsObj KsObj;
struct KsObj {
    int kind, oid;
    KSim *k;
    KsTimer tm, tm2;
    union {
        struct {
            int pin;
            uint8_t level, def, on;             /* the pin now; its default; the output is "on" (a duty above 0) */
            uint32_t max_duration, cycle, on_ticks;
            uint64_t end_time, cycle_start;     /* by when the next update must have begun (0: no limit running) */
            KsQueued *q;
            int qlen, qcap;
        } dout;
        struct {
            int step_pin, dir_pin;
            bool both, invert, level;
            uint8_t next_dir, dir;              /* for moves queued from now on; of the move being made */
            uint64_t last;                      /* the clock of the last step made (or set by reset_step_clock) */
            int64_t pos;
            KsMove *q;
            int qhead, qlen, qcap;
            uint32_t interval, left;            /* the move being made: to its next step; steps still to make */
            int32_t add;
            int trsync;                         /* stops when this one triggers; -1 */
            bool need_reset;                    /* stopped by a trigger: moves that still come are dropped until its clock is set anew */
        } st;
        struct {
            int pin;
            bool homing;
            uint8_t pin_value, sample_count, left, reason;
            uint32_t sample_ticks, rest_ticks;
            uint64_t nextwake;
            int trsync;
            bool over;                          /* in the middle of a run of samples */
        } es;
        struct {
            bool can_trigger;
            uint8_t reason, expire_reason;
            uint32_t report_ticks;
        } ts;
        struct {
            int pin;
            uint32_t sample_ticks, rest_ticks, value;
            uint8_t sample_count, state, range_count, invalid;
            uint16_t min, max;
            uint64_t next_begin;
        } adc;
        struct {
            int rx_pin, tx_pin;
            uint32_t bit_time;
            uint8_t answer[10];
            int answer_len;
        } tmc;
        struct {
            int cs_pin;
        } spi;
        struct {
            int spi_oid;
            uint32_t rest_ticks;
            uint16_t sequence, limit_count;
            uint8_t data[50];
            int data_count;
            bool on;
        } adxl;
        struct {
            int n, pin[8];
            uint8_t invert, pressed, last, ack_count, retransmit_count, retransmit;
            uint8_t report[8];
            int nreport;
            uint32_t rest_ticks;
        } btn;
        struct {
            int pin;
            uint8_t last;
            uint32_t count, poll_ticks, sample_ticks;
            uint64_t count_clock, next_report;
        } cnt;
        struct {
            int pin;
            uint16_t size;
            uint8_t *data;
        } neo;
        struct {
            int n, pin[5];
            uint8_t which, sample[5][120];
            int at;
        } fan;
        struct {                                /* the gauges' side of Creality's nozzle-pressure probe */
            int n, clk[4], sda[4], swap_pin;
            uint32_t tick_ticks;                /* the chip's clock ticks to one of the probe's (sys_time_duty us) */
            int32_t base[4];
            /* averaging (deal_avgs) */
            int avg_left, avg_n;
            int64_t avg_sum[4];
            /* streaming (read_pres) */
            uint32_t acq_ticks;
            int read_left;
            /* running (start_pres) */
            bool run, sending;
            uint8_t tri_dir, need_cnt, send_ms;
            uint32_t min_hold, max_hold, hftr_cut, lftr_k1;
            uint32_t ring_tick[32];
            int32_t ring[32][4];
            int ring_n, send_at, over_cnt;
            uint32_t buf_cnt, tri_time;
            uint8_t tri_chs;
        } pres;
        struct {                                /* the motor's side of it: Z stepped by the chip itself */
            int n, dir[4], step[4], swap_pin;
            uint8_t dir_inv[4], step_inv[4], level[4];
            uint32_t tick_ticks;
            bool run, sending;
            uint8_t dir_now, send_ms, duty, low_spd_nul;
            uint32_t step_cnt, done, step_us, acc_cnt, cur_us;
            uint32_t ring_tick[32], ring_step[32];
            int ring_n, send_at;
            uint32_t tri_time;
        } zs;
    } u;
};

typedef struct KsStr {
    char *text;
    int id;
} KsStr;

struct KSim {
    KsHw hw;
    char chip[32];
    /* the dictionary */
    KsCmdSlot cmd[KS_IDS];
    KsRspSlot rsp[KR_N];
    KsStr *str;
    int nstr;
    double freq;
    int adc_max, move_count_fw;
    bool both_edge;
    bool too_close_prints;              /* "Timer too close" is a line the firmware prints, not a reason to stop */
    int too_close_id;
    const uint8_t *blob;                /* identify's data: the dictionary compressed, as the firmware has it */
    uint32_t blob_len;
    /* the line */
    uint8_t rx[4096];
    int rx_len;
    bool held;                          /* a command is still being done: nothing further is taken or acknowledged until it is (ks_release()) */
    uint8_t seq;                        /* the sequence number expected next */
    /* time */
    uint64_t now, arrived;              /* the clock of the event being run; of the command being run */
    KsTimer **heap;
    int nheap, heap_cap;
    KsTimer stats_tm;
    /* state */
    bool shutdown, configured, restarting;
    int shutdown_id;
    uint32_t crc;
    KsObj **oid;
    int noid;
    int moves, move_count;              /* places of the move queue taken; how many there are */
    uint8_t pin_level[256];             /* what each pin was last driven to */
    /* the pins by name, as the dictionary lists them ("PA0": from 0 on, 16 of them), and those the firmware sets as it starts */
    struct {
        char name[16];
        int start, count;
    } pins[48];
    int npins;
    char initial_pins[128];
    const char *doing;                  /* the command being run */
    char error[160];                    /* why it stopped, for whoever asks */
    uint64_t steps, commands, too_close;
};

/* ---- small things ---- */

static uint16_t ks_crc16(const uint8_t *p, int n)
{
    uint16_t crc = 0xffff;
    int i;

    for (i = 0; i < n; i++) {
        uint8_t b = p[i] ^ (crc & 0xff);

        b ^= b << 4;
        crc = ((uint16_t)b << 8 | crc >> 8) ^ (b >> 4) ^ ((uint16_t)b << 3);
    }
    return crc;
}

/* a number as the protocol packs it: seven bits a byte, the top bit "more follows", the first byte's bits 5 and 6 both set: negative */
static int ks_put_vlq(uint8_t *p, int64_t value)
{
    int32_t v = (int32_t)value;
    int n = 0;

    if (v >= 0xc000000 || v < -0x4000000) {
        p[n++] = (v >> 28 & 0x7f) | 0x80;
    }
    if (v >= 0x180000 || v < -0x80000) {
        p[n++] = (v >> 21 & 0x7f) | 0x80;
    }
    if (v >= 0x3000 || v < -0x1000) {
        p[n++] = (v >> 14 & 0x7f) | 0x80;
    }
    if (v >= 0x60 || v < -0x20) {
        p[n++] = (v >> 7 & 0x7f) | 0x80;
    }
    p[n++] = v & 0x7f;
    return n;
}

static bool ks_get_vlq(const uint8_t *p, int n, int *i, int64_t *v)
{
    uint8_t c;
    int64_t x;

    if (*i >= n) {
        return false;
    }
    c = p[(*i)++];
    x = c & 0x7f;
    if ((c & 0x60) == 0x60) {
        x |= -0x20;
    }
    while (c & 0x80) {
        if (*i >= n) {
            return false;
        }
        c = p[(*i)++];
        x = x * 128 + (c & 0x7f);
    }
    *v = (int32_t)x;
    return true;
}

static void ks_say(KSim *k, const char *fmt, ...)
{
    char text[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (k->hw.say) {
        k->hw.say(k->hw.opaque, text);
    }
}

static void ks_pin_out(KSim *k, int pin, int level)
{
    k->pin_level[pin & 0xff] = level > 0;
    k->hw.pin_out(k->hw.opaque, pin, level);
}

/* a pin's number by its name ("PB5"; "PA0" from 0 on, 16 of them, is PA0 to PA15); -1: no such pin */
static int ks_pin_number(const KSim *k, const char *name, size_t len)
{
    size_t letters = 0;
    int i;

    while (letters < len && (name[letters] < '0' || name[letters] > '9')) {
        letters++;
    }
    for (i = 0; i < k->npins; i++) {
        const char *n = k->pins[i].name;
        size_t nl = strcspn(n, "0123456789");

        if (strlen(n) == len && !strncmp(n, name, len)) {
            return k->pins[i].start;
        }
        if (nl == letters && letters < len && n[nl] && !strncmp(n, name, letters)) {
            int at = atoi(name + letters) - atoi(n + nl);

            if (at >= 0 && at < k->pins[i].count) {
                return k->pins[i].start + at;
            }
        }
    }
    return -1;
}

/* a clock from the line: the 64-bit clock nearest to now that ends in those 32 bits */
static uint64_t ks_clock64(KSim *k, uint32_t c)
{
    return k->now + (int64_t)(int32_t)(c - (uint32_t)k->now);
}

static uint64_t ks_us(KSim *k, double us)
{
    return (uint64_t)(us * k->freq / 1e6 + 0.5);
}

/* ---- the heap of timers ---- */

static void ks_heap_put(KSim *k, int i, KsTimer *tm)
{
    k->heap[i] = tm;
    tm->at = i + 1;
}

static void ks_heap_up(KSim *k, int i)
{
    KsTimer *tm = k->heap[i];

    while (i > 0 && k->heap[(i - 1) / 2]->t > tm->t) {
        ks_heap_put(k, i, k->heap[(i - 1) / 2]);
        i = (i - 1) / 2;
    }
    ks_heap_put(k, i, tm);
}

static void ks_heap_down(KSim *k, int i)
{
    KsTimer *tm = k->heap[i];

    for (;;) {
        int c = 2 * i + 1;

        if (c >= k->nheap) {
            break;
        }
        if (c + 1 < k->nheap && k->heap[c + 1]->t < k->heap[c]->t) {
            c++;
        }
        if (k->heap[c]->t >= tm->t) {
            break;
        }
        ks_heap_put(k, i, k->heap[c]);
        i = c;
    }
    ks_heap_put(k, i, tm);
}

static void ks_timer_del(KSim *k, KsTimer *tm)
{
    int i = tm->at - 1;

    if (i < 0) {
        return;
    }
    tm->at = 0;
    k->nheap--;
    if (i < k->nheap) {
        ks_heap_put(k, i, k->heap[k->nheap]);
        ks_heap_up(k, i);
        ks_heap_down(k, k->heap[k->nheap]->at - 1);
    }
}

static void ks_timer_set(KSim *k, KsTimer *tm, uint64_t t)
{
    if (tm->at) {
        ks_timer_del(k, tm);
    }
    if (k->nheap == k->heap_cap) {
        k->heap_cap = k->heap_cap ? 2 * k->heap_cap : 64;
        k->heap = realloc(k->heap, k->heap_cap * sizeof(*k->heap));
    }
    tm->t = t;
    ks_heap_put(k, k->nheap, tm);
    k->nheap++;
    ks_heap_up(k, k->nheap - 1);
}

/* ---- sending ---- */

static void ks_send_block(KSim *k, const uint8_t *msg, int len)
{
    uint8_t b[KS_BLOCK_MAX];
    uint16_t crc;

    if (len + 5 > KS_BLOCK_MAX) {
        return;
    }
    b[0] = len + 5;
    b[1] = 0x10 | (k->seq & 0xf);
    if (len) {
        memcpy(b + 2, msg, len);
    }
    crc = ks_crc16(b, len + 2);
    b[len + 2] = crc >> 8;
    b[len + 3] = crc & 0xff;
    b[len + 4] = 0x7e;
    k->hw.send(k->hw.opaque, b, len + 5);
}

static void ks_shutdown(KSim *k, const char *why);
static void ks_hold(KSim *k);
static void ks_release(KSim *k);

/* a response: `v` are its arguments in the engine's order (for bytes: their count), `data` its bytes */
static void ks_send(KSim *k, int which, const int64_t *v, const uint8_t *data, int dlen)
{
    const KsRspSlot *r = &k->rsp[which];
    uint8_t m[KS_BLOCK_MAX + 16];
    int n, i;

    if (!r->have) {
        if (which != KR_SHUTDOWN && which != KR_IS_SHUTDOWN && !k->shutdown) {
            snprintf(k->error, sizeof(k->error), "this firmware's dictionary has no \"%s\" for the simulated chip to answer with", ks_rsps[which].name);
            ks_say(k, "%s", k->error);
            ks_shutdown(k, "Command request");
        }
        return;
    }
    n = ks_put_vlq(m, r->id);
    for (i = 0; i < r->nargs; i++) {
        if (r->type[i] == 's') {
            int len = dlen;

            if (n + 1 + len > KS_BLOCK_MAX - 5) {
                len = KS_BLOCK_MAX - 5 - n - 1;
            }
            m[n++] = len;
            memcpy(m + n, data, len);
            n += len;
        } else {
            if (n + 5 > KS_BLOCK_MAX - 5) {
                return;
            }
            n += ks_put_vlq(m + n, r->from[i] >= 0 ? v[r->from[i]] : 0);
        }
    }
    ks_send_block(k, m, n);
}

#define KS_SEND(k, which, ...) ks_send(k, which, (const int64_t[]){ __VA_ARGS__ }, NULL, 0)

static int ks_string_id(KSim *k, const char *text)
{
    int i;

    for (i = 0; i < k->nstr; i++) {
        if (!strcmp(k->str[i].text, text)) {
            return k->str[i].id;
        }
    }
    return -1;
}

static void ks_obj_stop(KSim *k, KsObj *o);

/* the chip stops, as the firmware's shutdown(): every output to its default, nothing moves, and it says why */
static void ks_shutdown(KSim *k, const char *why)
{
    int i, id = ks_string_id(k, why);

    if (k->shutdown) {
        return;
    }
    k->shutdown = true;
    k->shutdown_id = id >= 0 ? id : 0xffff;
    if (!k->error[0]) {
        snprintf(k->error, sizeof(k->error), "%s", why);
    }
    ks_say(k, "shutdown: %s", k->error);
    for (i = 0; i < k->noid; i++) {
        if (k->oid[i]) {
            ks_obj_stop(k, k->oid[i]);
        }
    }
    k->moves = 0;
    KS_SEND(k, KR_SHUTDOWN, (uint32_t)k->now, k->shutdown_id);
    ks_release(k);
}

/* the text of the error for a command without a model; the dictionary given to the engine has it as a static string (ks_dict_augment()) */
static void ks_no_model_text(char *out, size_t size, const char *command, const char *chip)
{
    snprintf(out, size, "%s: no model in the simulated chip - set chip.%s=emulated", command, chip);
}

static void ks_no_model(KSim *k, const char *command)
{
    char text[160];

    ks_no_model_text(text, sizeof(text), command, k->chip);
    snprintf(k->error, sizeof(k->error), "%s", text);
    ks_shutdown(k, text);
}

/*
 * Something was to happen at `clock`, and the command that says so came after it.  A real chip
 * says "Timer too close": Klipper's stops; Creality's firmware prints it and does the thing
 * late.  The dictionary says which this firmware is.  True: go on, late.
 */
static bool ks_too_close(KSim *k, uint64_t clock)
{
    if (clock >= k->arrived) {
        return true;
    }
    if (k->too_close++ < 20) {
        ks_say(k, "late: \"%s\" came %.3f ms after what it schedules", k->doing ? k->doing : "?", (double)(k->arrived - clock) * 1000 / k->freq);
    }
    if (k->too_close_prints) {
        uint8_t m[4];

        ks_send_block(k, m, ks_put_vlq(m, k->too_close_id));
        return true;
    }
    ks_shutdown(k, "Timer too close");
    return false;
}

/* ---- oids ---- */

static KsObj *ks_obj(KSim *k, int64_t oid, int kind)
{
    if (oid < 0 || oid >= k->noid || !k->oid[oid] || k->oid[oid]->kind != kind) {
        ks_shutdown(k, "Invalid oid type");
        return NULL;
    }
    return k->oid[oid];
}

static KsObj *ks_obj_new(KSim *k, int64_t oid, int kind)
{
    KsObj *o;

    if (oid < 0 || oid >= k->noid || k->oid[oid]) {
        ks_shutdown(k, "Can't assign oid");
        return NULL;
    }
    if (k->configured) {
        ks_shutdown(k, "Already finalized");
        return NULL;
    }
    o = calloc(1, sizeof(*o));
    o->kind = kind;
    o->oid = oid;
    o->k = k;
    o->tm.obj = o->tm2.obj = o;
    k->oid[oid] = o;
    return o;
}

static void ks_stepper_halt(KSim *k, KsObj *o)
{
    ks_timer_del(k, &o->tm);
    k->moves -= o->u.st.qlen;
    o->u.st.qlen = o->u.st.qhead = 0;
    o->u.st.left = 0;
}

static void ks_dout_set(KSim *k, KsObj *o, int level)
{
    o->u.dout.level = level;
    ks_pin_out(k, o->u.dout.pin, level);
}

static void ks_zs_stop(KSim *k, KsObj *o);
static void ks_pres_stop(KSim *k, KsObj *o);

/* at a shutdown */
static void ks_obj_stop(KSim *k, KsObj *o)
{
    ks_timer_del(k, &o->tm);
    ks_timer_del(k, &o->tm2);
    switch (o->kind) {
    case KO_DIGITAL_OUT:
        o->u.dout.qlen = 0;
        o->u.dout.on = false;
        o->u.dout.end_time = 0;
        ks_dout_set(k, o, o->u.dout.def);
        break;
    case KO_STEPPER:
        ks_stepper_halt(k, o);
        break;
    case KO_ENDSTOP:
        o->u.es.homing = false;
        break;
    case KO_TRSYNC:
        o->u.ts.can_trigger = false;
        break;
    case KO_ADXL:
        o->u.adxl.on = false;
        break;
    case KO_PRES:
        ks_pres_stop(k, o);
        break;
    case KO_ZSTEP:
        ks_zs_stop(k, o);
        break;
    }
}

static void ks_obj_free(KsObj *o)
{
    if (o->kind == KO_DIGITAL_OUT) {
        free(o->u.dout.q);
    } else if (o->kind == KO_STEPPER) {
        free(o->u.st.q);
    } else if (o->kind == KO_NEOPIXEL) {
        free(o->u.neo.data);
    }
    free(o);
}

/* ---- the basics ---- */

static void ks_identify(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    uint32_t offset = a[0], count = a[1];

    if (offset > k->blob_len) {
        offset = k->blob_len;
    }
    if (count > 40) {
        count = 40;
    }
    if (count > k->blob_len - offset) {
        count = k->blob_len - offset;
    }
    ks_send(k, KR_IDENTIFY, (const int64_t[]){ a[0], count }, k->blob + offset, count);
}

static void ks_get_uptime(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KS_SEND(k, KR_UPTIME, (uint32_t)(k->now >> 32), (uint32_t)k->now);
}

static void ks_get_clock(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KS_SEND(k, KR_CLOCK, (uint32_t)k->now);
}

static void ks_get_config(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KS_SEND(k, KR_CONFIG, k->configured, k->crc, k->shutdown, k->configured ? k->move_count : 0);
}

static void ks_allocate_oids(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (k->oid || a[0] < 0 || a[0] > KS_OIDS) {
        ks_shutdown(k, "oids already allocated");
        return;
    }
    k->noid = a[0];
    k->oid = calloc(k->noid + 1, sizeof(*k->oid));
}

static void ks_finalize_config(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (k->configured) {
        ks_shutdown(k, "Already finalized");
        return;
    }
    k->configured = true;
    k->crc = a[0];
    k->move_count = k->move_count_fw;
}

static void ks_clear_shutdown(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (!k->shutdown) {
        ks_shutdown(k, "Shutdown cleared when not shutdown");
        return;
    }
    k->shutdown = false;
    k->error[0] = 0;
}

static void ks_emergency_stop(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    ks_shutdown(k, "Command request");
}

static void ks_reset(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    k->restarting = true;
    if (k->hw.restart) {
        k->hw.restart(k->hw.opaque);
    }
}

static void ks_debug_nop(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
}

static void ks_debug_ping(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    ks_send(k, KR_PONG, (const int64_t[]){ dlen }, data, dlen);
}

/*
 * "stats": every five seconds the firmware says how long its tasks took (a count of runs, the
 * sum of their durations and of the squares).  Klipper only logs it ("mcu_awake").  A model has
 * no tasks: a steady small figure, 1000 runs of 10 us.
 */
static void ks_stats_event(KSim *k, KsTimer *tm)
{
    uint64_t run = ks_us(k, 10);

    KS_SEND(k, KR_STATS, 1000, 1000 * run, run * run * 1000 / 256);
    ks_timer_set(k, tm, tm->t + ks_us(k, 5e6));
}

/* ---- digital outputs, and their slow PWM ---- */

static void ks_dout_event(KSim *k, KsTimer *tm);

static void ks_config_digital_out(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_DIGITAL_OUT);

    if (!o) {
        return;
    }
    o->tm.fn = ks_dout_event;
    o->u.dout.pin = a[1];
    o->u.dout.def = !!a[3];
    o->u.dout.max_duration = a[4];
    ks_dout_set(k, o, !!a[2]);
}

static void ks_set_digital_out(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    ks_pin_out(k, a[0], !!a[1]);
}

static void ks_set_pwm_cycle(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_DIGITAL_OUT);

    if (!o) {
        return;
    }
    if (o->u.dout.qlen) {
        ks_shutdown(k, "Can not set soft pwm cycle ticks while updates pending");
        return;
    }
    o->u.dout.cycle = a[1];
}

/* the next thing this output does: a queued update that begins, an edge of its PWM, or its time running out */
static void ks_dout_arm(KSim *k, KsObj *o, uint64_t edge)
{
    uint64_t t = edge;

    if (o->u.dout.qlen && o->u.dout.q[0].clock < t) {
        t = o->u.dout.q[0].clock;
    }
    if (o->u.dout.end_time && o->u.dout.end_time < t) {
        t = o->u.dout.end_time;
    }
    if (t == UINT64_MAX) {
        ks_timer_del(k, &o->tm);
    } else {
        ks_timer_set(k, &o->tm, t);
    }
}

static void ks_dout_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    uint64_t edge = UINT64_MAX;

    if (o->u.dout.qlen && o->u.dout.q[0].clock <= k->now) {
        KsQueued q = o->u.dout.q[0];
        bool on = q.on_ticks > 0;

        memmove(o->u.dout.q, o->u.dout.q + 1, --o->u.dout.qlen * sizeof(q));
        k->moves--;
        o->u.dout.on_ticks = q.on_ticks;
        o->u.dout.on = on;
        o->u.dout.cycle_start = q.clock;
        /* an output held away from its default must be told again before max_duration is over */
        o->u.dout.end_time = o->u.dout.max_duration && on != o->u.dout.def ? q.clock + o->u.dout.max_duration : 0;
        ks_dout_set(k, o, on);
    } else if (o->u.dout.end_time && o->u.dout.end_time <= k->now) {
        ks_shutdown(k, "Missed scheduling of next digital out event");
        return;
    } else if (o->u.dout.on && o->u.dout.cycle && o->u.dout.on_ticks < o->u.dout.cycle) {
        /* an edge of the PWM: on at each cycle's start, off on_ticks later */
        uint64_t in = (k->now - o->u.dout.cycle_start) % o->u.dout.cycle;

        ks_dout_set(k, o, in < o->u.dout.on_ticks);
    }
    if (o->u.dout.on && o->u.dout.cycle && o->u.dout.on_ticks < o->u.dout.cycle) {
        uint64_t in = (k->now - o->u.dout.cycle_start) % o->u.dout.cycle;

        edge = k->now + (in < o->u.dout.on_ticks ? o->u.dout.on_ticks - in : o->u.dout.cycle - in);
    }
    ks_dout_arm(k, o, edge);
}

static void ks_queue_digital_out(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_DIGITAL_OUT);
    uint64_t clock = ks_clock64(k, a[1]);

    if (!o) {
        return;
    }
    if (o->u.dout.end_time && clock > o->u.dout.end_time) {
        ks_shutdown(k, "Scheduled digital out event will exceed max_duration");
        return;
    }
    if (!o->u.dout.qlen && !ks_too_close(k, clock)) {
        return;
    }
    if (clock < k->now) {
        clock = k->now;
    }
    if (++k->moves > k->move_count) {
        ks_shutdown(k, "Move queue overflow");
        return;
    }
    if (o->u.dout.qlen == o->u.dout.qcap) {
        o->u.dout.qcap = o->u.dout.qcap ? 2 * o->u.dout.qcap : 8;
        o->u.dout.q = realloc(o->u.dout.q, o->u.dout.qcap * sizeof(KsQueued));
    }
    o->u.dout.q[o->u.dout.qlen++] = (KsQueued){ clock, (uint32_t)a[2] };
    if (!o->tm.at || o->tm.t > clock) {
        ks_timer_set(k, &o->tm, clock);
    }
}

static void ks_update_digital_out(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_DIGITAL_OUT);

    if (!o) {
        return;
    }
    if (o->u.dout.qlen) {
        ks_shutdown(k, "update_digital_out not valid with active queue");
        return;
    }
    o->u.dout.on = !!a[1];
    o->u.dout.on_ticks = a[1] ? UINT32_MAX : 0;
    o->u.dout.end_time = o->u.dout.max_duration && o->u.dout.on != o->u.dout.def ? k->now + o->u.dout.max_duration : 0;
    ks_dout_set(k, o, !!a[1]);
    ks_dout_arm(k, o, UINT64_MAX);
}

/* ---- steppers ---- */

static void ks_trsync_trigger_now(KSim *k, KsObj *ts, int reason);

static void ks_step_make(KSim *k, KsObj *o)
{
    if (o->u.st.both) {
        ks_pin_out(k, o->u.st.step_pin, !k->pin_level[o->u.st.step_pin & 0xff]);
    } else {
        ks_pin_out(k, o->u.st.step_pin, !o->u.st.invert);
        ks_pin_out(k, o->u.st.step_pin, o->u.st.invert);
    }
    o->u.st.pos += o->u.st.dir ? 1 : -1;
    k->steps++;
}

/* the next queued move becomes the one being made; false: none waits */
static bool ks_step_load(KSim *k, KsObj *o)
{
    KsMove *m;

    if (!o->u.st.qlen) {
        return false;
    }
    m = &o->u.st.q[o->u.st.qhead];
    o->u.st.qhead = (o->u.st.qhead + 1) % o->u.st.qcap;
    o->u.st.qlen--;
    k->moves--;
    o->u.st.interval = m->interval;
    o->u.st.add = m->add;
    o->u.st.left = m->count;
    o->u.st.dir = m->dir;
    if (k->pin_level[o->u.st.dir_pin & 0xff] != m->dir) {
        ks_pin_out(k, o->u.st.dir_pin, m->dir);     /* (the pin as it stands: Creality's probe steps the same motor by itself) */
    }
    return true;
}

static void ks_step_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    ks_step_make(k, o);
    o->u.st.last = tm->t;
    o->u.st.interval += o->u.st.add;
    if (!--o->u.st.left && !ks_step_load(k, o)) {
        return;
    }
    ks_timer_set(k, tm, o->u.st.last + o->u.st.interval);
}

static void ks_config_stepper(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_STEPPER);

    if (!o) {
        return;
    }
    o->tm.fn = ks_step_event;
    o->u.st.step_pin = a[1];
    o->u.st.dir_pin = a[2];
    /* invert_step below 0: a step at every edge, where the firmware can (STEPPER_BOTH_EDGE) */
    o->u.st.both = a[3] < 0 && k->both_edge;
    o->u.st.invert = a[3] > 0;
    o->u.st.level = o->u.st.invert;
    o->u.st.trsync = -1;
    o->u.st.dir = 0;
    ks_pin_out(k, o->u.st.step_pin, o->u.st.level);
    ks_pin_out(k, o->u.st.dir_pin, 0);
}

static void ks_queue_step(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_STEPPER);
    KsMove m = { (uint32_t)a[1], (int32_t)(int16_t)a[3], (uint16_t)a[2], 0 };

    if (!o) {
        return;
    }
    if (!m.count) {
        ks_shutdown(k, "Invalid count parameter");
        return;
    }
    if (o->u.st.need_reset) {
        return;
    }
    m.dir = o->u.st.next_dir;
    if (++k->moves > k->move_count) {
        ks_shutdown(k, "Move queue overflow");
        return;
    }
    if (o->u.st.qlen == o->u.st.qcap) {
        int cap = o->u.st.qcap ? 2 * o->u.st.qcap : 64, i;
        KsMove *q = malloc(cap * sizeof(*q));

        for (i = 0; i < o->u.st.qlen; i++) {
            q[i] = o->u.st.q[(o->u.st.qhead + i) % o->u.st.qcap];
        }
        free(o->u.st.q);
        o->u.st.q = q;
        o->u.st.qhead = 0;
        o->u.st.qcap = cap;
    }
    o->u.st.q[(o->u.st.qhead + o->u.st.qlen++) % o->u.st.qcap] = m;
    if (!o->u.st.left) {
        /* the stepper stands: this move begins, its first step one interval after the last step's clock */
        /* (the chip's clock is 32 bits: after "reset_step_clock clock=0" the interval alone says when) */
        uint64_t first = ks_clock64(k, (uint32_t)o->u.st.last + m.interval);

        if (!ks_too_close(k, first)) {
            return;
        }
        ks_step_load(k, o);
        ks_timer_set(k, &o->tm, first < k->now ? k->now : first);
    }
}

static void ks_set_next_step_dir(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_STEPPER);

    if (o) {
        o->u.st.next_dir = !!a[1];
    }
}

static void ks_reset_step_clock(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_STEPPER);

    if (!o) {
        return;
    }
    if (o->u.st.left) {
        ks_shutdown(k, "Can't reset time when stepper active");
        return;
    }
    o->u.st.last = ks_clock64(k, a[1]);
    o->u.st.need_reset = false;
}

static void ks_stepper_get_position(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_STEPPER);

    if (o) {
        KS_SEND(k, KR_STEPPER_POSITION, a[0], (int32_t)o->u.st.pos);
    }
}

static void ks_stepper_stop_on_trigger(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_STEPPER);

    if (o && ks_obj(k, a[1], KO_TRSYNC)) {
        o->u.st.trsync = a[1];
    }
}

/* ---- trsync: several things that stop together ---- */

static void ks_trsync_report_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    KS_SEND(k, KR_TRSYNC_STATE, o->oid, 1, 0, (uint32_t)k->now);
    if (o->u.ts.report_ticks) {
        ks_timer_set(k, tm, tm->t + o->u.ts.report_ticks);
    }
}

static void ks_trsync_expire_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    ks_trsync_trigger_now(k, o, o->u.ts.expire_reason);
}

/* it triggers: what hangs on it stops.  False: it had already */
static bool ks_trsync_do(KSim *k, KsObj *ts, int reason)
{
    int i;

    if (!ts->u.ts.can_trigger) {
        return false;
    }
    ts->u.ts.can_trigger = false;
    ts->u.ts.reason = reason;
    ks_timer_del(k, &ts->tm);
    ks_timer_del(k, &ts->tm2);
    for (i = 0; i < k->noid; i++) {
        KsObj *o = k->oid[i];

        if (o && o->kind == KO_STEPPER && o->u.st.trsync == ts->oid) {
            /* the moves Klipper sent before it knew are not made: it reads the position and sets the clock anew first */
            ks_stepper_halt(k, o);
            o->u.st.trsync = -1;
            o->u.st.need_reset = true;
        } else if (o && o->kind == KO_ENDSTOP && o->u.es.homing && o->u.es.trsync == ts->oid) {
            o->u.es.homing = false;
            ks_timer_del(k, &o->tm);
        }
    }
    return true;
}

static void ks_trsync_trigger_now(KSim *k, KsObj *ts, int reason)
{
    if (ks_trsync_do(k, ts, reason)) {
        KS_SEND(k, KR_TRSYNC_STATE, ts->oid, 0, reason, (uint32_t)k->now);
    }
}

static void ks_config_trsync(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_TRSYNC);

    if (o) {
        o->tm.fn = ks_trsync_report_event;
        o->tm2.fn = ks_trsync_expire_event;
    }
}

static void ks_trsync_start(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_TRSYNC);
    uint64_t clock = ks_clock64(k, a[1]);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    ks_timer_del(k, &o->tm2);
    o->u.ts.can_trigger = true;
    o->u.ts.reason = 0;
    o->u.ts.report_ticks = a[2];
    o->u.ts.expire_reason = a[3];
    if (o->u.ts.report_ticks) {
        if (!ks_too_close(k, clock)) {
            return;
        }
        ks_timer_set(k, &o->tm, clock < k->now ? k->now : clock);
    }
}

static void ks_trsync_set_timeout(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_TRSYNC);
    uint64_t clock = ks_clock64(k, a[1]);

    if (o && o->u.ts.can_trigger) {
        ks_timer_set(k, &o->tm2, clock < k->now ? k->now : clock);
    }
}

static void ks_trsync_trigger(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_TRSYNC);

    if (!o) {
        return;
    }
    ks_trsync_do(k, o, a[1]);           /* stopped by the printer's computer: its own report is the answer */
    KS_SEND(k, KR_TRSYNC_STATE, a[0], 0, o->u.ts.reason, 0);
}

/* ---- end switches ---- */

static void ks_endstop_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    int val = k->hw.pin_in(k->hw.opaque, o->u.es.pin);

    if (!o->u.es.over) {
        /* a look every rest_ticks */
        o->u.es.nextwake = tm->t + o->u.es.rest_ticks;
        if (!!val != !!o->u.es.pin_value) {
            ks_timer_set(k, tm, o->u.es.nextwake);
            return;
        }
        o->u.es.over = true;
        o->u.es.left = o->u.es.sample_count;
    } else if (!!val != !!o->u.es.pin_value) {
        /* not held: back to looking */
        o->u.es.over = false;
        ks_timer_set(k, tm, o->u.es.nextwake > tm->t ? o->u.es.nextwake : tm->t + o->u.es.rest_ticks);
        return;
    }
    if (o->u.es.left <= 1) {
        KsObj *ts = o->u.es.trsync >= 0 && o->u.es.trsync < k->noid ? k->oid[o->u.es.trsync] : NULL;

        o->u.es.homing = o->u.es.over = false;
        if (ts && ts->kind == KO_TRSYNC) {
            ks_trsync_trigger_now(k, ts, o->u.es.reason);
        }
        return;
    }
    o->u.es.left--;
    ks_timer_set(k, tm, tm->t + o->u.es.sample_ticks);
}

static void ks_config_endstop(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_ENDSTOP);

    if (o) {
        o->tm.fn = ks_endstop_event;
        o->u.es.pin = a[1];
        k->hw.pin_input(k->hw.opaque, a[1], !!a[2]);
    }
}

static void ks_endstop_home(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ENDSTOP);
    uint64_t clock = ks_clock64(k, a[1]);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    o->u.es.homing = o->u.es.over = false;
    if (!a[3]) {
        return;                         /* sample_count 0: homing is off */
    }
    o->u.es.sample_ticks = a[2];
    o->u.es.sample_count = a[3];
    o->u.es.rest_ticks = a[4] ? a[4] : 1;
    o->u.es.pin_value = a[5];
    o->u.es.trsync = a[6];
    o->u.es.reason = a[7];
    if (!ks_too_close(k, clock)) {
        return;
    }
    o->u.es.homing = true;
    ks_timer_set(k, &o->tm, clock < k->now ? k->now : clock);
}

static void ks_endstop_query_state(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ENDSTOP);

    if (o) {
        KS_SEND(k, KR_ENDSTOP_STATE, a[0], o->u.es.homing, (uint32_t)(o->tm.at ? o->tm.t : k->now), k->hw.pin_in(k->hw.opaque, o->u.es.pin));
    }
}

/* ---- analogue inputs ---- */

static void ks_adc_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    o->u.adc.value += k->hw.adc(k->hw.opaque, o->u.adc.pin);
    if (++o->u.adc.state < o->u.adc.sample_count) {
        ks_timer_set(k, tm, tm->t + o->u.adc.sample_ticks);
        return;
    }
    if (o->u.adc.value < o->u.adc.min || o->u.adc.value > o->u.adc.max) {
        if (++o->u.adc.invalid >= o->u.adc.range_count) {
            ks_shutdown(k, "ADC out of range");
            return;
        }
    } else {
        o->u.adc.invalid = 0;
    }
    o->u.adc.next_begin += o->u.adc.rest_ticks;
    KS_SEND(k, KR_ANALOG_IN_STATE, o->oid, (uint32_t)o->u.adc.next_begin, o->u.adc.value);
    o->u.adc.value = 0;
    o->u.adc.state = 0;
    ks_timer_set(k, tm, o->u.adc.next_begin);
}

static void ks_config_analog_in(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_ANALOG_IN);

    if (o) {
        o->tm.fn = ks_adc_event;
        o->u.adc.pin = a[1];
    }
}

static void ks_query_analog_in(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ANALOG_IN);
    uint64_t clock = ks_clock64(k, a[1]);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    o->u.adc.sample_ticks = a[2];
    o->u.adc.sample_count = a[3];
    o->u.adc.rest_ticks = a[4];
    o->u.adc.min = a[5];
    o->u.adc.max = a[6];
    o->u.adc.range_count = a[7] ? a[7] : 1;
    o->u.adc.state = o->u.adc.invalid = 0;
    o->u.adc.value = 0;
    if (!o->u.adc.sample_count) {
        return;
    }
    if (!ks_too_close(k, clock)) {
        return;
    }
    o->u.adc.next_begin = clock < k->now ? k->now : clock;
    ks_timer_set(k, &o->tm, o->u.adc.next_begin);
}

/* ---- stepper drivers' serial lines ---- */

/*
 * Klipper sends a driver's datagram as the line's bits, ten to a byte (a start bit 0, the
 * byte's eight bits lowest first, a stop bit 1), packed lowest bit first into bytes; and
 * wants the answer the same way.
 */
static int ks_tmc_unpack(const uint8_t *in, int len, uint8_t *out)
{
    int n = len * 8 / 10, i, b;

    for (i = 0; i < n; i++) {
        out[i] = 0;
        for (b = 0; b < 8; b++) {
            int bit = i * 10 + 1 + b;

            out[i] |= (in[bit / 8] >> (bit % 8) & 1) << b;
        }
    }
    return n;
}

static int ks_tmc_pack(const uint8_t *in, int n, uint8_t *out)
{
    int len = (n * 10 + 7) / 8, i, b;

    memset(out, 0, len);
    for (i = 0; i < n; i++) {
        for (b = 0; b < 8; b++) {
            int bit = i * 10 + 1 + b;

            out[bit / 8] |= (in[i] >> b & 1) << (bit % 8);
        }
        out[(i * 10 + 9) / 8] |= 1 << ((i * 10 + 9) % 8);
    }
    return len;
}

static void ks_tmc_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    ks_send(k, KR_TMCUART, (const int64_t[]){ o->oid, o->u.tmc.answer_len }, o->u.tmc.answer, o->u.tmc.answer_len);
}

static void ks_config_tmcuart(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_TMCUART);

    if (o) {
        o->tm.fn = ks_tmc_event;
        o->u.tmc.rx_pin = a[1];
        o->u.tmc.tx_pin = a[3];
        o->u.tmc.bit_time = a[4];
    }
}

/* a[1] the count of the bytes to write (they are `data`), a[2] how many to read */
static void ks_tmcuart_send(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_TMCUART);
    uint8_t msg[16], ans[8];
    int n, read = a[2];

    if (!o) {
        return;
    }
    if (dlen > 10 || read > 10 || read < 0) {
        ks_shutdown(k, "tmcuart data too large");
        return;
    }
    if (o->tm.at) {
        /* the answer to the one before has not gone out yet: it goes now, this one's in its turn */
        ks_timer_del(k, &o->tm);
        ks_tmc_event(k, &o->tm);
    }
    n = ks_tmc_unpack(data, dlen, msg);
    o->u.tmc.answer_len = 0;
    if (k->hw.tmc(k->hw.opaque, o->u.tmc.tx_pin, o->u.tmc.rx_pin, msg, n, ans) == 8 && read == 10) {
        o->u.tmc.answer_len = ks_tmc_pack(ans, 8, o->u.tmc.answer);
    } else if (read) {
        /* nothing answers: the line stays high */
        memset(o->u.tmc.answer, 0xff, read);
        o->u.tmc.answer_len = read;
    }
    /* the answer when the exchange is over on the wire: the bits out, a pause, the bits in */
    ks_timer_set(k, &o->tm, k->now + (uint64_t)o->u.tmc.bit_time * (dlen * 8 + (read ? read * 8 + 12 : 4)));
}

/* ---- SPI, and the accelerometer on it ---- */

static void ks_config_spi(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_SPI);

    if (o) {
        o->u.spi.cs_pin = a[1];
        ks_pin_out(k, a[1], !a[2]);
    }
}

static void ks_config_spi_without_cs(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_SPI);

    if (o) {
        o->u.spi.cs_pin = -1;
    }
}

static void ks_spi_set_bus(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    ks_obj(k, a[0], KO_SPI);            /* which bus and how fast: the devices are found by their select pins */
}

static bool ks_spi_do(KSim *k, KsObj *spi, const uint8_t *out, uint8_t *in, int len)
{
    if (!k->hw.spi || !k->hw.spi(k->hw.opaque, spi->u.spi.cs_pin, out, in, len)) {
        memset(in, 0xff, len);
        return false;
    }
    return true;
}

static void ks_spi_transfer(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_SPI);
    uint8_t in[KS_BLOCK_MAX];

    if (o) {
        ks_spi_do(k, o, data, in, dlen);
        ks_send(k, KR_SPI_TRANSFER, (const int64_t[]){ a[0], dlen }, in, dlen);
    }
}

static void ks_spi_send(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_SPI);
    uint8_t in[KS_BLOCK_MAX];

    if (o) {
        ks_spi_do(k, o, data, in, dlen);
    }
}

/*
 * An ADXL345 read as Klipper's firmware reads it.  While it measures, the firmware asks the
 * chip for a measurement and its queue's fill (registers 0x32 to 0x39 in one transfer) every
 * rest_ticks, and again at once while more wait; ten measurements, five bytes each, go out as
 * one adxl345_data.  A queue found full (32) counts as a limit event.  The five bytes: X's,
 * Y's and Z's low bytes, then X's high five bits with Z's bits 8 to 10 above them, then Y's
 * high five bits with Z's bits 11 and 12 above.
 */
#define ADXL_POWER_CTL  0x2d
#define ADXL_DATAX0     0x32
#define ADXL_FIFO_STATUS 0x39
#define ADXL_READ       0x80
#define ADXL_MULTI      0x40

static KsObj *ks_adxl_spi(KSim *k, KsObj *o)
{
    KsObj *spi = o->u.adxl.spi_oid < k->noid ? k->oid[o->u.adxl.spi_oid] : NULL;

    return spi && spi->kind == KO_SPI ? spi : NULL;
}

static void ks_adxl_report(KSim *k, KsObj *o)
{
    ks_send(k, KR_ADXL_DATA, (const int64_t[]){ o->oid, o->u.adxl.sequence, o->u.adxl.data_count }, o->u.adxl.data, o->u.adxl.data_count);
    o->u.adxl.data_count = 0;
    o->u.adxl.sequence++;
}

/* one measurement taken from the chip; how many it says still wait */
static int ks_adxl_take(KSim *k, KsObj *o)
{
    KsObj *spi = ks_adxl_spi(k, o);
    uint8_t out[9] = { ADXL_DATAX0 | ADXL_READ | ADXL_MULTI }, in[9];
    uint8_t *d = o->u.adxl.data + o->u.adxl.data_count;
    int fifo;

    if (!spi || !ks_spi_do(k, spi, out, in, 9)) {
        memset(in, 0, sizeof(in));
    }
    fifo = in[8] & 0x7f;
    d[0] = in[1];
    d[1] = in[3];
    d[2] = in[5];
    d[3] = (in[2] & 0x1f) | (in[6] << 5);
    d[4] = (in[4] & 0x1f) | ((in[6] << 2) & 0x60);
    o->u.adxl.data_count += 5;
    if (o->u.adxl.data_count + 5 > (int)sizeof(o->u.adxl.data)) {
        ks_adxl_report(k, o);
    }
    if (fifo >= 31) {
        o->u.adxl.limit_count++;
    }
    return fifo;
}

static void ks_adxl_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    int fifo, n = 0;

    if (!o->u.adxl.on) {
        /* the first: the chip is told to measure */
        KsObj *spi = ks_adxl_spi(k, o);
        uint8_t out[2] = { ADXL_POWER_CTL, 0x08 }, in[2];

        if (spi) {
            ks_spi_do(k, spi, out, in, 2);
        }
        o->u.adxl.on = true;
        ks_timer_set(k, tm, tm->t + o->u.adxl.rest_ticks);
        return;
    }
    do {
        fifo = ks_adxl_take(k, o);
    } while (fifo > 1 && ++n < 32);
    ks_timer_set(k, tm, tm->t + o->u.adxl.rest_ticks);
}

static void ks_config_adxl345(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_ADXL);

    if (o) {
        o->tm.fn = ks_adxl_event;
        o->u.adxl.spi_oid = a[1];
    }
}

static void ks_adxl_status(KSim *k, KsObj *o)
{
    KsObj *spi = ks_adxl_spi(k, o);
    uint8_t out[2] = { ADXL_FIFO_STATUS | ADXL_READ }, in[2] = { 0, 0 };

    if (spi) {
        ks_spi_do(k, spi, out, in, 2);
    }
    /* the look at the chip took a transfer of two bytes: some tens of microseconds */
    KS_SEND(k, KR_ADXL_STATUS, o->oid, (uint32_t)k->now, (uint32_t)ks_us(k, 20), o->u.adxl.sequence, o->u.adxl.data_count, in[1] & 0x7f, o->u.adxl.limit_count);
}

static void ks_query_adxl345(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ADXL);
    KsObj *spi;

    if (!o) {
        return;
    }
    spi = ks_adxl_spi(k, o);
    ks_timer_del(k, &o->tm);
    if (!a[2]) {
        /* the end: the chip is told to stop, what it still holds is taken and sent */
        uint8_t out[2] = { ADXL_POWER_CTL, 0x00 }, in[2];
        int n = 0;

        if (!o->u.adxl.on) {
            return;
        }
        if (spi) {
            ks_spi_do(k, spi, out, in, 2);
        }
        o->u.adxl.on = false;
        while (n++ < 33) {
            uint8_t q[2] = { ADXL_FIFO_STATUS | ADXL_READ }, r[2] = { 0, 0 };

            if (spi) {
                ks_spi_do(k, spi, q, r, 2);
            }
            if (!(r[1] & 0x7f)) {
                break;
            }
            ks_adxl_take(k, o);
        }
        if (o->u.adxl.data_count) {
            ks_adxl_report(k, o);
        }
        ks_adxl_status(k, o);
        return;
    }
    o->u.adxl.rest_ticks = a[2];
    o->u.adxl.sequence = o->u.adxl.limit_count = 0;
    o->u.adxl.data_count = 0;
    o->u.adxl.on = false;
    if (!ks_too_close(k, ks_clock64(k, a[1]))) {
        return;
    }
    ks_timer_set(k, &o->tm, ks_clock64(k, a[1]) < k->now ? k->now : ks_clock64(k, a[1]));
}

static void ks_query_adxl345_status(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ADXL);

    if (o) {
        ks_adxl_status(k, o);
    }
}

/* ---- buttons (a filament switch) ---- */

static void ks_buttons_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    uint8_t cur = 0;
    int i;

    for (i = 0; i < o->u.btn.n; i++) {
        cur |= (k->hw.pin_in(k->hw.opaque, o->u.btn.pin[i]) ? 1 : 0) << i;
    }
    /* taken when two looks in a row see the same */
    if (cur == o->u.btn.last && cur != o->u.btn.pressed) {
        o->u.btn.pressed = cur;
        if (o->u.btn.nreport < 8) {
            o->u.btn.report[o->u.btn.nreport++] = cur;
        }
        o->u.btn.retransmit = 0;
    }
    o->u.btn.last = cur;
    if (o->u.btn.nreport) {
        /* said at once, and again every retransmit_count looks until the printer's computer has said it has it */
        if (!o->u.btn.retransmit) {
            ks_send(k, KR_BUTTONS_STATE, (const int64_t[]){ o->oid, o->u.btn.ack_count, o->u.btn.nreport }, o->u.btn.report, o->u.btn.nreport);
            o->u.btn.retransmit = o->u.btn.retransmit_count;
        } else {
            o->u.btn.retransmit--;
        }
    }
    ks_timer_set(k, tm, tm->t + o->u.btn.rest_ticks);
}

static void ks_config_buttons(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_BUTTONS);

    if (!o) {
        return;
    }
    if (a[1] > 8) {
        ks_shutdown(k, "Max of 8 buttons");
        return;
    }
    o->tm.fn = ks_buttons_event;
    o->u.btn.n = a[1];
}

static void ks_buttons_add(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_BUTTONS);

    if (!o) {
        return;
    }
    if (a[1] < 0 || a[1] >= o->u.btn.n) {
        ks_shutdown(k, "Set button past maximum button count");
        return;
    }
    o->u.btn.pin[a[1]] = a[2];
    k->hw.pin_input(k->hw.opaque, a[2], !!a[3]);
}

static void ks_buttons_query(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_BUTTONS);
    uint64_t clock = ks_clock64(k, a[1]);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    if (!a[2]) {
        return;
    }
    o->u.btn.rest_ticks = a[2];
    o->u.btn.retransmit_count = a[3];
    o->u.btn.invert = a[4];
    /* what counts as "nothing pressed" to begin with: the first report says how it is */
    o->u.btn.pressed = o->u.btn.last = o->u.btn.invert & ((1 << o->u.btn.n) - 1);
    o->u.btn.nreport = 0;
    o->u.btn.ack_count = 0;
    ks_timer_set(k, &o->tm, clock < k->now ? k->now : clock);
}

static void ks_buttons_ack(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_BUTTONS);
    int n = a[1];

    if (!o) {
        return;
    }
    if (n > o->u.btn.nreport) {
        n = o->u.btn.nreport;
    }
    memmove(o->u.btn.report, o->u.btn.report + n, o->u.btn.nreport - n);
    o->u.btn.nreport -= n;
    o->u.btn.ack_count += n;
    o->u.btn.retransmit = 0;
}

/* ---- a counter of edges (a fan's speed signal, Klipper's own way) ---- */

static void ks_counter_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    uint8_t now = !!k->hw.pin_in(k->hw.opaque, o->u.cnt.pin);

    if (now != o->u.cnt.last) {
        o->u.cnt.last = now;
        o->u.cnt.count++;
        o->u.cnt.count_clock = tm->t;
    }
    if (tm->t >= o->u.cnt.next_report) {
        o->u.cnt.next_report += o->u.cnt.sample_ticks;
        KS_SEND(k, KR_COUNTER_STATE, o->oid, (uint32_t)o->u.cnt.next_report, o->u.cnt.count, (uint32_t)o->u.cnt.count_clock);
    }
    ks_timer_set(k, tm, tm->t + o->u.cnt.poll_ticks);
}

static void ks_config_counter(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_COUNTER);

    if (o) {
        o->tm.fn = ks_counter_event;
        o->u.cnt.pin = a[1];
        k->hw.pin_input(k->hw.opaque, a[1], !!a[2]);
    }
}

static void ks_query_counter(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_COUNTER);
    uint64_t clock = ks_clock64(k, a[1]);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    if (!a[2]) {
        return;
    }
    o->u.cnt.poll_ticks = a[2];
    o->u.cnt.sample_ticks = a[3];
    o->u.cnt.next_report = clock < k->now ? k->now : clock;
    ks_timer_set(k, &o->tm, o->u.cnt.next_report);
}

/* ---- light strips ---- */

static void ks_config_neopixel(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_NEOPIXEL);

    if (!o) {
        return;
    }
    if (a[2] <= 0 || a[2] > 4096) {
        ks_shutdown(k, "Invalid neopixel data_size");
        return;
    }
    o->u.neo.pin = a[1];
    o->u.neo.size = a[2];
    o->u.neo.data = calloc(1, o->u.neo.size);
    ks_pin_out(k, a[1], 0);
}

static void ks_neopixel_update(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_NEOPIXEL);

    if (!o) {
        return;
    }
    if (a[1] < 0 || a[1] + dlen > o->u.neo.size) {
        ks_shutdown(k, "Invalid neopixel update command");
        return;
    }
    memcpy(o->u.neo.data + a[1], data, dlen);
}

static void ks_neopixel_send(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_NEOPIXEL);

    if (o) {
        if (k->hw.leds) {
            k->hw.leds(k->hw.opaque, o->u.neo.pin, o->u.neo.data, o->u.neo.size);
        }
        KS_SEND(k, KR_NEOPIXEL_RESULT, a[0], 1);
    }
}

/*
 * ---- Creality's fan check ----
 * Asked (query_fancheck, which fans: a bit each), the firmware looks at those fans' speed
 * signals 120 times, 1/3200 s apart, and says each one's speed: from the mean length of the
 * signal's high stretches, 48000 over that many looks, in turns a minute - a fan at 4800 turns
 * a minute, whose signal is high for ten looks, reads 4800; a signal that does not change reads 0.
 */
#define KS_FAN_LOOKS    120

static void ks_fancheck_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    int64_t v[6] = { o->oid };
    int f, i;

    if (o->u.fan.at < KS_FAN_LOOKS) {
        for (f = 0; f < 5; f++) {
            o->u.fan.sample[f][o->u.fan.at] = (o->u.fan.which >> f & 1) && f < o->u.fan.n && k->hw.pin_in(k->hw.opaque, o->u.fan.pin[f]);
        }
        o->u.fan.at++;
        ks_timer_set(k, tm, tm->t + (uint64_t)(k->freq / 3200));
        return;
    }
    for (f = 0; f < 5; f++) {
        const uint8_t *s = o->u.fan.sample[f];
        int first = -1, last = -1, high = 0, runs = 0;

        /* whole high stretches only: from the first change to the last */
        for (i = 1; i < KS_FAN_LOOKS; i++) {
            if (s[i] != s[i - 1]) {
                if (first < 0) {
                    first = i;
                }
                last = i;
            }
        }
        for (i = first; first >= 0 && i < last; i++) {
            high += s[i];
            runs += s[i] && (i == first || !s[i - 1]);
        }
        v[1 + f] = runs && high ? 48000 * runs / high : 0;
    }
    ks_send(k, KR_FAN_STATUS, v, NULL, 0);
    o->u.fan.at = 0;
    o->u.fan.which = 0;
}

static void ks_config_fancheck(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_FANCHECK);
    int i;

    if (!o) {
        return;
    }
    if (a[1] > 5) {
        ks_shutdown(k, "The fan number is more than USR_EXTRAS_FAN_MAX");
        return;
    }
    o->tm.fn = ks_fancheck_event;
    o->u.fan.n = a[1];
    for (i = 0; i < o->u.fan.n; i++) {
        o->u.fan.pin[i] = a[2 + 2 * i];
        k->hw.pin_input(k->hw.opaque, o->u.fan.pin[i], !!a[3 + 2 * i]);
    }
}

static void ks_query_fancheck(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_FANCHECK);

    if (!o) {
        return;
    }
    if (!a[1] || (a[1] & ~0x1f)) {
        ks_shutdown(k, "args[1] is invalid");
        return;
    }
    o->u.fan.which = a[1];
    o->u.fan.at = 0;
    ks_timer_set(k, &o->tm, k->now + ks_us(k, 500));
}

#include "klipper_sim_prtouch.c.inc"

/* ---- the commands the engine has a model of: name, its arguments in the handler's order ('*': bytes, the place holds their count) ---- */

static const struct KsCmd {
    const char *name, *args;
    KsHandler *fn;
    int flags;
} ks_cmds[] = {
    { "identify", "offset count", ks_identify, KS_IN_SHUTDOWN },
    { "get_uptime", "", ks_get_uptime, KS_IN_SHUTDOWN },
    { "get_clock", "", ks_get_clock, KS_IN_SHUTDOWN },
    { "get_config", "", ks_get_config, KS_IN_SHUTDOWN },
    { "allocate_oids", "count", ks_allocate_oids },
    { "finalize_config", "crc", ks_finalize_config },
    { "clear_shutdown", "", ks_clear_shutdown, KS_IN_SHUTDOWN },
    { "emergency_stop", "", ks_emergency_stop, KS_IN_SHUTDOWN },
    { "reset", "", ks_reset, KS_IN_SHUTDOWN },
    { "debug_nop", "", ks_debug_nop, KS_IN_SHUTDOWN },
    { "debug_ping", "data*", ks_debug_ping, KS_IN_SHUTDOWN },
    { "config_digital_out", "oid pin value default_value max_duration", ks_config_digital_out },
    { "set_digital_out", "pin value", ks_set_digital_out },
    { "set_digital_out_pwm_cycle", "oid cycle_ticks", ks_set_pwm_cycle },
    { "queue_digital_out", "oid clock on_ticks", ks_queue_digital_out },
    { "update_digital_out", "oid value", ks_update_digital_out },
    { "config_stepper", "oid step_pin dir_pin invert_step step_pulse_ticks", ks_config_stepper },
    { "queue_step", "oid interval count add", ks_queue_step },
    { "set_next_step_dir", "oid dir", ks_set_next_step_dir },
    { "reset_step_clock", "oid clock", ks_reset_step_clock },
    { "stepper_get_position", "oid", ks_stepper_get_position },
    { "stepper_stop_on_trigger", "oid trsync_oid", ks_stepper_stop_on_trigger },
    { "config_trsync", "oid", ks_config_trsync },
    { "trsync_start", "oid report_clock report_ticks expire_reason", ks_trsync_start },
    { "trsync_set_timeout", "oid clock", ks_trsync_set_timeout },
    { "trsync_trigger", "oid reason", ks_trsync_trigger },
    { "config_endstop", "oid pin pull_up", ks_config_endstop },
    { "endstop_home", "oid clock sample_ticks sample_count rest_ticks pin_value trsync_oid trigger_reason", ks_endstop_home },
    { "endstop_query_state", "oid", ks_endstop_query_state },
    { "config_analog_in", "oid pin", ks_config_analog_in },
    { "query_analog_in", "oid clock sample_ticks sample_count rest_ticks min_value max_value range_check_count", ks_query_analog_in },
    { "config_tmcuart", "oid rx_pin pull_up tx_pin bit_time", ks_config_tmcuart },
    { "tmcuart_send", "oid write* read", ks_tmcuart_send },
    { "config_spi", "oid pin cs_active_high", ks_config_spi },
    { "config_spi_without_cs", "oid", ks_config_spi_without_cs },
    { "spi_set_bus", "oid spi_bus mode rate", ks_spi_set_bus },
    { "spi_set_software_bus", "oid miso_pin mosi_pin sclk_pin mode rate", ks_spi_set_bus },
    { "spi_transfer", "oid data*", ks_spi_transfer },
    { "spi_send", "oid data*", ks_spi_send },
    { "config_adxl345", "oid spi_oid", ks_config_adxl345 },
    { "query_adxl345", "oid clock rest_ticks", ks_query_adxl345 },
    { "query_adxl345_status", "oid", ks_query_adxl345_status },
    { "config_buttons", "oid button_count", ks_config_buttons },
    { "buttons_add", "oid pos pin pull_up", ks_buttons_add },
    { "buttons_query", "oid clock rest_ticks retransmit_count invert", ks_buttons_query },
    { "buttons_ack", "oid count", ks_buttons_ack },
    { "config_counter", "oid pin pull_up", ks_config_counter },
    { "query_counter", "oid clock poll_ticks sample_ticks", ks_query_counter },
    { "config_neopixel", "oid pin data_size bit_max_ticks reset_min_ticks", ks_config_neopixel },
    { "neopixel_update", "oid pos data*", ks_neopixel_update },
    { "neopixel_send", "oid", ks_neopixel_send },
    { "config_fancheck", "oid fan_num fan0_pin pull_up0 fan1_pin pull_up1 fan2_pin pull_up2 fan3_pin pull_up3 fan4_pin pull_up4", ks_config_fancheck },
    { "query_fancheck", "oid which_fan", ks_query_fancheck },
    KS_PRTOUCH_COMMANDS
};
#define KS_NCMDS    ((int)(sizeof(ks_cmds) / sizeof(ks_cmds[0])))

/* ---- the dictionary ---- */

/*
 * The firmware's dictionary is JSON; this reads as much of JSON as that takes and hands every
 * value that is not itself an object to `leaf`, with the keys that lead to it (at most four deep;
 * a list's items come with the list's key, numbered by `index`).
 */
typedef struct KsJson {
    const char *p, *end;
    char key[4][192];
    void (*leaf)(void *ctx, int depth, char key[4][192], int index, const char *text, bool is_string);
    void *ctx;
    bool bad;
} KsJson;

static void ks_json_space(KsJson *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t')) {
        j->p++;
    }
}

/* a string, its escapes undone as far as a dictionary has any; false at a malformed one */
static bool ks_json_string(KsJson *j, char *out, size_t size)
{
    size_t n = 0;

    if (j->p >= j->end || *j->p != '"') {
        return false;
    }
    for (j->p++; j->p < j->end && *j->p != '"'; j->p++) {
        char c = *j->p;

        if (c == '\\' && j->p + 1 < j->end) {
            c = *++j->p;
            c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
            if (c == 'u' && j->p + 4 < j->end) {
                char hex[5] = { j->p[1], j->p[2], j->p[3], j->p[4], 0 };

                c = (char)strtol(hex, NULL, 16);
                j->p += 4;
            }
        }
        if (n + 1 < size) {
            out[n++] = c;
        }
    }
    out[n] = 0;
    if (j->p >= j->end) {
        return false;
    }
    j->p++;
    return true;
}

static void ks_json_value(KsJson *j, int depth, int index)
{
    char text[192];

    ks_json_space(j);
    if (j->p >= j->end || j->bad) {
        j->bad = true;
        return;
    }
    if (*j->p == '{') {
        j->p++;
        for (;;) {
            char key[192];

            ks_json_space(j);
            if (j->p < j->end && *j->p == '}') {
                j->p++;
                return;
            }
            if (!ks_json_string(j, key, sizeof(key))) {
                j->bad = true;
                return;
            }
            ks_json_space(j);
            if (j->p >= j->end || *j->p++ != ':') {
                j->bad = true;
                return;
            }
            if (depth < 4) {
                memcpy(j->key[depth], key, sizeof(key));
            }
            ks_json_value(j, depth + 1, -1);
            ks_json_space(j);
            if (j->bad || j->p >= j->end) {
                j->bad = true;
                return;
            }
            if (*j->p == ',') {
                j->p++;
            }
        }
    }
    if (*j->p == '[') {
        int i = 0;

        j->p++;
        for (;;) {
            ks_json_space(j);
            if (j->p < j->end && *j->p == ']') {
                j->p++;
                return;
            }
            ks_json_value(j, depth, i++);
            ks_json_space(j);
            if (j->bad || j->p >= j->end) {
                j->bad = true;
                return;
            }
            if (*j->p == ',') {
                j->p++;
            }
        }
    }
    if (*j->p == '"') {
        if (!ks_json_string(j, text, sizeof(text))) {
            j->bad = true;
            return;
        }
        if (depth <= 4) {
            j->leaf(j->ctx, depth, j->key, index, text, true);
        }
        return;
    }
    {
        size_t n = 0;

        while (j->p < j->end && !strchr(",}] \n\r\t", *j->p)) {
            if (n + 1 < sizeof(text)) {
                text[n++] = *j->p;
            }
            j->p++;
        }
        text[n] = 0;
        if (!n) {
            j->bad = true;
            return;
        }
        if (depth <= 4) {
            j->leaf(j->ctx, depth, j->key, index, text, false);
        }
    }
}

/* the arguments of a message's format "name a=%c b=%u ...": their names (to `names`, each KS_NAME long) and kinds; how many */
static int ks_format_args(const char *f, char names[KS_ARGS][KS_NAME], char *type)
{
    const char *p = strchr(f, ' ');
    int n = 0;

    while (p && n < KS_ARGS) {
        const char *eq, *end;
        size_t len;

        p++;
        eq = strchr(p, '=');
        end = strchr(p, ' ');
        if (!eq || (end && end < eq)) {
            p = end;
            continue;
        }
        len = eq - p < KS_NAME - 1 ? eq - p : KS_NAME - 1;
        memcpy(names[n], p, len);
        names[n][len] = 0;
        type[n] = memchr(eq, 's', end ? (size_t)(end - eq) : strlen(eq)) ? 's' : 'v';
        n++;
        p = end;
    }
    return n;
}

/* which of the names in `list` ("a b c*") is `name`; -1: none */
static int ks_list_index(const char *list, const char *name)
{
    size_t len = strlen(name);
    int i = 0;

    while (*list) {
        size_t l = strcspn(list, " ");
        size_t bare = l && list[l - 1] == '*' ? l - 1 : l;

        if (bare == len && !strncmp(list, name, len)) {
            return i;
        }
        i++;
        list += l;
        list += *list == ' ';
    }
    return -1;
}

static int ks_list_count(const char *list)
{
    int n = 0;

    while (*list) {
        n++;
        list += strcspn(list, " ");
        list += *list == ' ';
    }
    return n;
}

static const struct KsCmd *ks_cmd_find(const char *format)
{
    size_t len = strcspn(format, " ");
    int i;

    for (i = 0; i < KS_NCMDS; i++) {
        if (strlen(ks_cmds[i].name) == len && !strncmp(ks_cmds[i].name, format, len)) {
            return &ks_cmds[i];
        }
    }
    return NULL;
}

/* the command's slot filled from its format; false: the engine has no model of it as this firmware has it */
static bool ks_cmd_bind(KsCmdSlot *slot, const char *format)
{
    const struct KsCmd *c = ks_cmd_find(format);
    char names[KS_ARGS][KS_NAME];
    int i;

    memset(slot, 0, sizeof(*slot));
    slot->known = 1;
    snprintf(slot->name, sizeof(slot->name), "%.*s", (int)strcspn(format, " "), format);
    slot->nargs = ks_format_args(format, names, slot->type);
    if (!c || slot->nargs != ks_list_count(c->args)) {
        return false;
    }
    for (i = 0; i < slot->nargs; i++) {
        slot->to[i] = ks_list_index(c->args, names[i]);
        if (slot->to[i] < 0) {
            return false;
        }
    }
    slot->fn = c->fn;
    slot->flags = c->flags;
    return true;
}

static void ks_dict_leaf(void *ctx, int depth, char key[4][192], int index, const char *text, bool is_string)
{
    KSim *k = ctx;

    if (depth == 2 && !strcmp(key[0], "commands") && !is_string) {
        int id = atoi(text);

        if (KS_ID(id) >= 0 && KS_ID(id) < KS_IDS) {
            ks_cmd_bind(&k->cmd[KS_ID(id)], key[1]);
        }
    } else if (depth == 2 && (!strcmp(key[0], "responses") || !strcmp(key[0], "output")) && !is_string) {
        int id = atoi(text), i, j;
        size_t len = strcspn(key[1], " ");

        if (!strcmp(key[0], "output")) {
            if (!strcmp(key[1], "Timer too close")) {
                k->too_close_prints = true;
                k->too_close_id = id;
            }
            return;
        }
        for (i = 0; i < KR_N; i++) {
            if (strlen(ks_rsps[i].name) == len && !strncmp(ks_rsps[i].name, key[1], len)) {
                KsRspSlot *r = &k->rsp[i];
                char names[KS_ARGS][KS_NAME];

                r->id = id;
                r->nargs = ks_format_args(key[1], names, r->type);
                r->have = true;
                for (j = 0; j < r->nargs; j++) {
                    r->from[j] = ks_list_index(ks_rsps[i].args, names[j]);
                }
            }
        }
    } else if (depth == 2 && !strcmp(key[0], "config") && strcmp(key[1], "INITIAL_PINS")) {
        if (!strcmp(key[1], "CLOCK_FREQ")) {
            k->freq = atof(text);
        } else if (!strcmp(key[1], "ADC_MAX")) {
            k->adc_max = atoi(text);
        } else if (!strcmp(key[1], "STEPPER_BOTH_EDGE")) {
            k->both_edge = atoi(text) != 0;
        }
    } else if (depth == 2 && !strcmp(key[0], "config") && !strcmp(key[1], "INITIAL_PINS")) {
        snprintf(k->initial_pins, sizeof(k->initial_pins), "%s", text);
    } else if (depth == 3 && !strcmp(key[0], "enumerations") && !strcmp(key[1], "pin") && !is_string) {
        if (index <= 0 && k->npins < 48) {
            snprintf(k->pins[k->npins].name, sizeof(k->pins[0].name), "%s", key[2]);
            k->pins[k->npins].start = atoi(text);
            k->pins[k->npins].count = 1;
            k->npins++;
        } else if (index == 1 && k->npins) {
            k->pins[k->npins - 1].count = atoi(text);
        }
    } else if (depth == 3 && !strcmp(key[0], "enumerations") && !strcmp(key[1], "static_string_id") && !is_string) {
        k->str = realloc(k->str, (k->nstr + 1) * sizeof(*k->str));
        k->str[k->nstr].text = strdup(key[2]);
        k->str[k->nstr].id = atoi(text);
        k->nstr++;
    }
}

typedef struct KsAugment {
    char (*name)[KS_NAME];              /* the commands without a model */
    int max_id, n;
} KsAugment;

static void ks_augment_leaf(void *ctx, int depth, char key[4][192], int index, const char *text, bool is_string)
{
    KsAugment *g = ctx;

    if (depth == 3 && !strcmp(key[0], "enumerations") && !strcmp(key[1], "static_string_id") && !is_string) {
        if (atoi(text) > g->max_id) {
            g->max_id = atoi(text);
        }
    } else if (depth == 2 && !strcmp(key[0], "commands") && !is_string) {
        KsCmdSlot slot;

        if (!ks_cmd_bind(&slot, key[1])) {
            g->name = realloc(g->name, (g->n + 1) * sizeof(*g->name));
            memcpy(g->name[g->n++], slot.name, KS_NAME);
        }
    }
}

/*
 * The dictionary with a static string added for every command the engine has no model of
 * ("<command>: no model in the simulated chip - set chip.<name>=emulated"), numbered after
 * the firmware's own: the reason the chip gives when such a command comes, readable in
 * Klipper's log and on the printer's screen.  NULL: nothing to add (every command has a
 * model), or no list of static strings to add to.  The caller frees it.
 */
static char *ks_dict_augment(const char *json, size_t len, const char *chip, int *added)
{
    KsAugment g = { 0 };
    KsJson j = { .p = json, .end = json + len, .leaf = ks_augment_leaf, .ctx = &g };
    const char *at;
    char *out, *add;
    size_t head, add_len = 0;
    int i;

    ks_json_value(&j, 0, -1);
    *added = 0;
    /* the list itself: the name as a key with an object for its value (the words also stand in messages' formats) */
    for (at = strstr(json, "\"static_string_id\""); at; at = strstr(at + 1, "\"static_string_id\"")) {
        const char *p = at + strlen("\"static_string_id\"");

        p += strspn(p, " \t\r\n");
        if (*p == ':' && p[1 + strspn(p + 1, " \t\r\n")] == '{') {
            at = strchr(p, '{');
            break;
        }
    }
    if (j.bad || !g.n || !at) {
        free(g.name);
        return NULL;
    }
    add = malloc((size_t)g.n * 256);
    for (i = 0; i < g.n; i++) {
        char why[160];

        ks_no_model_text(why, sizeof(why), g.name[i], chip);
        add_len += snprintf(add + add_len, 256, "\"%s\":%d,", why, g.max_id + 1 + i);
    }
    head = at + 1 - json;
    out = malloc(len + add_len + 1);
    memcpy(out, json, head);
    memcpy(out + head, add, add_len);
    memcpy(out + head + add_len, json + head, len - head);
    out[len + add_len] = 0;
    free(add);
    free(g.name);
    *added = g.n;
    return out;
}

/* ---- the engine as a whole ---- */

static void ks_clear(KSim *k)
{
    int i;

    for (i = 0; i < k->noid; i++) {
        if (k->oid[i]) {
            ks_obj_free(k->oid[i]);
        }
    }
    free(k->oid);
    k->oid = NULL;
    k->noid = 0;
    k->nheap = 0;
    k->stats_tm.at = 0;
    k->shutdown = k->configured = k->restarting = false;
    k->crc = 0;
    k->moves = 0;
    k->move_count = 0;
    k->rx_len = 0;
    k->held = false;
    k->seq = 0;
    k->error[0] = 0;
}

/*
 * A chip of this dictionary (JSON text; not kept).  `blob` is what identify gives out: the
 * dictionary compressed as the firmware has it (kept by the caller for the chip's life).
 * move_count: the firmware's own number of places in its move queue.  NULL: not a dictionary.
 */
static KSim *ksim_new(const KsHw *hw, const char *chip, const char *json, size_t len, const uint8_t *blob, uint32_t blob_len, int move_count)
{
    KSim *k = calloc(1, sizeof(*k));
    KsJson j = { .p = json, .end = json + len, .leaf = ks_dict_leaf, .ctx = k };

    k->hw = *hw;
    snprintf(k->chip, sizeof(k->chip), "%s", chip);
    k->blob = blob;
    k->blob_len = blob_len;
    k->move_count_fw = move_count;
    k->adc_max = 4095;
    ks_json_value(&j, 0, -1);
    if (j.bad || k->freq <= 0 || !k->rsp[KR_IDENTIFY].have) {
        free(k);
        return NULL;
    }
    k->stats_tm.fn = ks_stats_event;
    return k;
}

static void ksim_wake(KSim *k)
{
    k->hw.wake_at(k->hw.opaque, k->nheap ? k->heap[0]->t : UINT64_MAX);
}

/* the chip starts (again): its clock is `now` (0 at its power-on), nothing is configured, and it says "starting" */
static void ksim_restart(KSim *k, uint64_t now)
{
    ks_clear(k);
    k->now = k->arrived = now;
    {
        /* the pins the firmware sets as it starts: "PC7,!PB0" - high, or low after a "!" */
        const char *p = k->initial_pins;

        while (*p) {
            size_t l = strcspn(p, ",");
            bool low = *p == '!';
            int pin = ks_pin_number(k, p + low, l - low);

            if (pin >= 0) {
                ks_pin_out(k, pin, !low);
            }
            p += l;
            p += *p == ',';
        }
    }
    if (k->rsp[KR_STARTING].have) {
        KS_SEND(k, KR_STARTING, 0);
    }
    if (k->rsp[KR_STATS].have) {
        ks_timer_set(k, &k->stats_tm, now + ks_us(k, 5e6));
    }
    ksim_wake(k);
}

/* run what is due by the chip's clock `now` */
static void ksim_run(KSim *k, uint64_t now)
{
    while (k->nheap && k->heap[0]->t <= now && !k->restarting) {
        KsTimer *tm = k->heap[0];

        ks_timer_del(k, tm);
        if (tm->t > k->now) {
            k->now = tm->t;
        }
        tm->fn(k, tm);
    }
    if (now > k->now) {
        k->now = now;
    }
    ksim_wake(k);
}

static void ks_message(KSim *k, const uint8_t *m, int len, int *i)
{
    int64_t id, v, a[KS_ARGS] = { 0 };
    const uint8_t *data = NULL;
    const KsCmdSlot *c;
    int dlen = 0, n;

    if (!ks_get_vlq(m, len, i, &id) || KS_ID(id) < 0 || KS_ID(id) >= KS_IDS || !k->cmd[KS_ID(id)].known) {
        ks_shutdown(k, "Invalid command");
        *i = len;
        return;
    }
    c = &k->cmd[KS_ID(id)];
    for (n = 0; n < c->nargs; n++) {
        if (c->type[n] == 's') {
            if (*i >= len || *i + 1 + m[*i] > len) {
                ks_shutdown(k, "Command parser error");
                *i = len;
                return;
            }
            dlen = m[*i];
            data = m + *i + 1;
            *i += 1 + dlen;
            v = dlen;
        } else if (!ks_get_vlq(m, len, i, &v)) {
            ks_shutdown(k, "Command parser error");
            *i = len;
            return;
        }
        if (c->to[n] >= 0) {
            a[c->to[n]] = v;
        }
    }
    k->commands++;
    if (!c->fn) {
        if (!k->shutdown) {
            ks_no_model(k, c->name);
        } else {
            KS_SEND(k, KR_IS_SHUTDOWN, k->shutdown_id);
        }
        return;
    }
    if (k->shutdown && !(c->flags & KS_IN_SHUTDOWN)) {
        KS_SEND(k, KR_IS_SHUTDOWN, k->shutdown_id);
        return;
    }
    k->doing = c->name;
    c->fn(k, a, data, dlen);
}

/* the blocks that have come are run, one after another, until one's command holds the line (ks_release()) */
static void ks_pump(KSim *k)
{
    while (k->rx_len && !k->held && !k->restarting) {
        int blen = k->rx[0], at = 2;
        uint16_t crc;

        if (blen < 5 || blen > KS_BLOCK_MAX) {
            /* not a block's start: on to the byte after the next end mark */
            uint8_t *e = memchr(k->rx, 0x7e, k->rx_len);
            int drop = e ? e + 1 - k->rx : k->rx_len;

            memmove(k->rx, k->rx + drop, k->rx_len - drop);
            k->rx_len -= drop;
            if (e) {
                ks_send_block(k, NULL, 0);              /* "this is where I am": the sender sends again */
            }
            continue;
        }
        if (k->rx_len < blen) {
            break;
        }
        crc = ks_crc16(k->rx, blen - 3);
        if (k->rx[blen - 1] != 0x7e || k->rx[blen - 3] != crc >> 8 || k->rx[blen - 2] != (crc & 0xff) || (k->rx[1] & 0xf0) != 0x10) {
            k->rx[0] = 0;                               /* dropped as above */
            continue;
        }
        if ((k->rx[1] & 0xf) == (k->seq & 0xf)) {
            k->seq = (k->seq + 1) & 0xf;
            while (at < blen - 3 && !k->restarting) {
                ks_message(k, k->rx, blen - 3, &at);
            }
        }
        if (k->restarting) {
            return;                                     /* the chip is gone: ksim_restart() comes */
        }
        memmove(k->rx, k->rx + blen, k->rx_len - blen);
        k->rx_len -= blen;
        if (!k->held) {
            ks_send_block(k, NULL, 0);
        }
    }
}

/*
 * A command the firmware does not come back from until it is done (Creality's probe averaging
 * its gauges): the block it came in is acknowledged only then, and what came after it waits -
 * which is what keeps Klipper from asking again while the answer is still being made.
 */
static void ks_hold(KSim *k)
{
    k->held = true;
}

static void ks_release(KSim *k)
{
    if (k->held) {
        k->held = false;
        ks_send_block(k, NULL, 0);
        k->arrived = k->now;
        ks_pump(k);
    }
}

/* bytes from the printer's computer, come at the chip's clock `now` */
static void ksim_rx(KSim *k, const uint8_t *buf, int len, uint64_t now)
{
    ksim_run(k, now);
    if (!k->held) {
        k->arrived = now;
    }
    if (len > (int)sizeof(k->rx) - k->rx_len) {
        len = sizeof(k->rx) - k->rx_len;
    }
    memcpy(k->rx + k->rx_len, buf, len);
    k->rx_len += len;
    ks_pump(k);
    ksim_wake(k);
}

#ifdef KLIPPER_SIM_TEST
#include "klipper_sim_test.c.inc"
#endif
#ifdef KLIPPER_SIM_REPLAY
#include "klipper_sim_replay.c.inc"
#endif
