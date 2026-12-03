/*
 * A simulated controller chip on the simulated printer (printer_boards.c includes this).
 *
 *     -M printer-boards,desc=...,chip=N,world=...,sim=<the chip's firmware file>      (no -kernel)
 *
 * The chip's emulator runs as for an emulated chip - the same line to the printer's computer,
 * the same shared world and clock, the same reports of how far it is behind - but nothing
 * runs in its processor: the model of klipper_sim.c.inc speaks Klipper's protocol on the line
 * and works the pins, which reach the printer's parts by the very calls the chip model makes
 * for a firmware (board_pin_out(), board_adc_read(), the pins' levels).  Three kinds of part
 * are spoken to a level higher than their wires, since no firmware bangs the bits: a stepper
 * driver gets its datagram whole, an accelerometer its bytes, a strain gauge's converter is
 * asked for its conversion.
 *
 * The firmware file is not run.  It is read for the one thing the printer's computer must
 * see as the firmware's own: its dictionary (commands, their numbers, constants, version),
 * which Klipper firmware carries compressed (zlib) in its image.
 *
 * The chip's clock is the machine's time (QEMU_CLOCK_VIRTUAL: the printer's one shared,
 * slowed time) from the chip's start, at the dictionary's CLOCK_FREQ.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "klipper_sim.c.inc"

#define SIM_WAKE_APART_NS   (50 * SCALE_US)     /* the model is woken no more often: steps in between are made together, each at its own clock */

typedef struct SimChip {
    BoardState *board;
    GD32State *mcu;
    KSim *k;
    QEMUTimer *timer, *restart_timer;
    int64_t t0;                         /* the machine's time at the chip's clock 0 */
    int64_t last_run;
    uint8_t *blob;                      /* the dictionary, compressed, as identify gives it out */
    uint32_t blob_len;
    bool as_firmware;                   /* ... byte for byte the firmware's own */
    int added;                          /* static strings added for commands without a model */
    char version[96], mcu_name[32];
    uint64_t driven[4];                 /* pins the model drives or has made inputs */
    uint64_t runs;
} SimChip;

static uint64_t sim_clock(SimChip *c, int64_t ns)
{
    return muldiv64(MAX(ns - c->t0, 0), (uint32_t)c->k->freq, NANOSECONDS_PER_SECOND);
}

static int64_t sim_ns(SimChip *c, uint64_t clock)
{
    return c->t0 + muldiv64_round_up(clock, NANOSECONDS_PER_SECOND, (uint32_t)c->k->freq);
}

static void sim_send(void *opaque, const uint8_t *buf, int len)
{
    SimChip *c = opaque;

    gd32_sim_send(c->mcu, buf, len);
}

static void sim_wake_at(void *opaque, uint64_t clock)
{
    SimChip *c = opaque;

    if (clock == UINT64_MAX) {
        timer_del(c->timer);
    } else {
        timer_mod(c->timer, MAX(sim_ns(c, clock), c->last_run + SIM_WAKE_APART_NS));
    }
}

static void sim_run(void *opaque)
{
    SimChip *c = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    c->last_run = now;
    c->runs++;
    ksim_run(c->k, sim_clock(c, now));
}

static void sim_pin_out(void *opaque, int pin, int level)
{
    SimChip *c = opaque;

    c->driven[pin >> 6 & 3] |= 1ull << (pin & 63);
    gd32_sim_pin(c->mcu, pin, level > 0, false);
}

static void sim_pin_input(void *opaque, int pin, int pull)
{
    SimChip *c = opaque;

    c->driven[pin >> 6 & 3] |= 1ull << (pin & 63);
    gd32_sim_pin(c->mcu, pin, -1, pull);
}

static int sim_pin_in(void *opaque, int pin)
{
    SimChip *c = opaque;

    return gd32_get_pin(c->mcu, pin);
}

/* the converter's input on a pin: PA0-7 are inputs 0-7, PB0-1 8 and 9, PC0-5 10 to 15; the chip's own temperature 16 */
static unsigned sim_adc(void *opaque, int pin)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int port = pin / 16, n = pin % 16, channel = -1;

    if (pin == ks_pin_number(c->k, "ADC_TEMPERATURE", 15)) {
        channel = 16;
    } else if (port == 0 && n < 8) {
        channel = n;
    } else if (port == 1 && n < 2) {
        channel = 8 + n;
    } else if (port == 2 && n < 6) {
        channel = 10 + n;
    }
    return channel < 0 ? 0 : board_adc_read(&s->link[s->chip], channel);
}

/*
 * A datagram to the stepper driver whose line is on these pins.  The driver model takes it as
 * it takes one read off the wire; for a read, its answer is made as for the wire and taken
 * back out of the bits it would have sent.
 */
static int sim_tmc(void *opaque, int tx_pin, int rx_pin, const uint8_t *msg, int len, uint8_t answer[8])
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int i, b;

    for (i = 0; i < s->d->ndriver; i++) {
        Driver *d = &s->driver[i];

        if (!d->timer || d->tx_pin != (s->chip << 8 | tx_pin) || (len != 4 && len != 8)) {
            continue;
        }
        d->read_waits = false;
        driver_datagram(d, msg, len, c->mcu->hz / 40000, gd32_cycles(c->mcu));
        if (!d->read_waits) {
            return 0;
        }
        driver_answer(d, gd32_cycles(c->mcu));
        timer_del(d->timer);
        for (b = 0; b < 8; b++) {
            int bit, v = 0;

            for (bit = 0; bit < 8; bit++) {
                int at = b * 10 + 1 + bit;

                v |= (int)(d->bits[at / 64] >> (at % 64) & 1) << bit;
            }
            answer[b] = v;
        }
        d->nbits = d->sent = 0;
        d->read_waits = false;
        return 8;
    }
    return 0;
}

/* bytes to the accelerometer whose select line is this pin; each byte's answer comes with the next, as on the wire */
static bool sim_spi(void *opaque, int cs_pin, const uint8_t *out, uint8_t *in, int len)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int i, n;

    for (i = 0; i < NACCEL; i++) {
        Accel *a = &s->accel[i];

        if (!a->timer || cs_pin < 0 || a->d->cs != (s->chip << 8 | cs_pin)) {
            continue;
        }
        a->selected = true;
        a->nbit = a->nbyte = 0;
        a->out = 0;
        for (n = 0; n < len; n++) {
            in[n] = accel_spi_byte(a, out[n]);
        }
        a->selected = false;
        return true;
    }
    return false;
}

/* an HX711: is a conversion ready; and (value != NULL) it is read, which starts the next */
static bool sim_gauge(void *opaque, int clk_pin, int data_pin, int32_t *value)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int i;

    for (i = 0; i < s->d->ngauge; i++) {
        Gauge *g = &s->gauge[i];

        if (!g->timer || s->d->gauge[i].cs1237 || s->d->gauge[i].clock_pin != (s->chip << 8 | clk_pin)) {
            continue;
        }
        if (g->hx.converting) {
            return false;
        }
        if (value) {
            *value = (int32_t)(g->hx.value << 8) >> 8;
            g->hx.converting = true;
            pin_set(s, s->d->gauge[i].data_pin, 1);
            timer_mod(g->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / GAUGE_HZ);
        }
        return true;
    }
    return false;
}

static void sim_leds(void *opaque, int pin, const uint8_t *data, int len)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int n;

    for (n = 0; n < NLED; n++) {
        if (s->d->led[n].pin == (s->chip << 8 | pin)) {
            len = MIN(len, LED_MAX * 4);
            memcpy(s->w->led[n], data, len);
            s->w->led_bytes[n] = len;
        }
    }
}

static void sim_say(void *opaque, const char *text)
{
    SimChip *c = opaque;

    info_report("simulated chip \"%s\": %s", c->board->d->mcu_name[c->board->chip], text);
}

/* the chip starts again: every pin let go (heaters off), the clock at 0, nothing configured */
static void sim_restart_now(void *opaque)
{
    SimChip *c = opaque;
    int pin;

    for (pin = 0; pin < 256; pin++) {
        if (c->driven[pin >> 6] >> (pin & 63) & 1) {
            gd32_sim_pin(c->mcu, pin, -1, false);
        }
    }
    memset(c->driven, 0, sizeof(c->driven));
    c->t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    c->last_run = c->t0;
    ksim_restart(c->k, 0);
}

static void sim_restart(void *opaque)
{
    SimChip *c = opaque;

    timer_mod(c->restart_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void sim_rx(void *board, const uint8_t *buf, int size)
{
    McuLink *l = board;
    SimChip *c = l->board->sim;

    ksim_rx(c->k, buf, size, sim_clock(c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
}

/*
 * The dictionary in a Klipper firmware image: a zlib stream that unpacks to JSON with
 * "commands" in it.  Found by trying every place a zlib stream could begin.  The text
 * (to free), and where the stream is in the image.
 */
static char *sim_find_dictionary(const uint8_t *fw, size_t len, size_t *text_len, size_t *at, size_t *zlen)
{
    size_t i;

    for (i = 0; i + 2 < len; i++) {
        z_stream z = { 0 };
        size_t cap = 256 * 1024;
        char *out;
        int r;

        if (fw[i] != 0x78 || (fw[i] << 8 | fw[i + 1]) % 31) {
            continue;
        }
        out = g_malloc(cap + 1);
        z.next_in = (Bytef *)(fw + i);
        z.avail_in = MIN(len - i, (size_t)UINT_MAX);
        z.next_out = (Bytef *)out;
        z.avail_out = cap;
        if (inflateInit(&z) != Z_OK) {
            g_free(out);
            continue;
        }
        r = inflate(&z, Z_FINISH);
        inflateEnd(&z);
        out[z.total_out] = 0;
        if (r == Z_STREAM_END && z.total_out > 64 && out[0] == '{' && strstr(out, "\"commands\"") && strstr(out, "\"responses\"")) {
            *text_len = z.total_out;
            *at = i;
            *zlen = z.total_in;
            return out;
        }
        g_free(out);
    }
    return NULL;
}

/* a string value of the dictionary's top ("version") or of its "config" ("MCU"), for the status line */
static void sim_dict_value(const char *json, const char *key, char *out, size_t size)
{
    g_autofree char *pat = g_strdup_printf("\"%s\"", key);
    const char *p = strstr(json, pat);

    out[0] = 0;
    p = p ? strchr(p + strlen(pat), '"') : NULL;
    if (p) {
        snprintf(out, size, "%.*s", (int)strcspn(p + 1, "\""), p + 1);
    }
}

/*
 * How many moves the firmware's queue holds (its "config" answer's move_count): what is left
 * of the chip's memory, so a number of the firmware build.  Those of Creality's K1 firmware
 * as their emulated chips say them; else Klipper's usual order of size for the chip.
 */
static int sim_move_count(const char *mcu)
{
    static const struct { const char *mcu; int moves; } known[] = {
        { "gd32f303xe", 3794 }, { "gd32f303xb", 1790 }, { "gd32e230x8", 1193 },
    };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(known); i++) {
        if (!strcmp(mcu, known[i].mcu)) {
            return known[i].moves;
        }
    }
    return 1024;
}

/* the machine is reset: the chip starts again once everything else has been (its pins among it) */
static void sim_chip_reset(void *opaque)
{
    sim_restart(opaque);
}

static void sim_chip_init(BoardState *s)
{
    static const KsHw hw = {
        .send = sim_send, .wake_at = sim_wake_at, .pin_out = sim_pin_out, .pin_input = sim_pin_input, .pin_in = sim_pin_in,
        .adc = sim_adc, .tmc = sim_tmc, .spi = sim_spi, .gauge = sim_gauge, .leds = sim_leds, .restart = sim_restart, .say = sim_say,
    };
    SimChip *c = g_new0(SimChip, 1);
    const char *name = s->d->mcu_name[s->chip];
    g_autofree char *fw = NULL, *more = NULL;
    char *json;
    size_t fw_len, json_len, at, zlen;
    KsHw mine = hw;
    GError *err = NULL;

    if (s->d->stm32[s->chip] || s->d->at32[s->chip] || s->d->family[s->chip] == GD32_H737) {
        error_report("sim: chip \"%s\" is of a kind that has no simulated model yet (the K1 family's chips have)", name);
        exit(1);
    }
    if (!g_file_get_contents(s->sim_fw, &fw, &fw_len, &err)) {
        error_report("sim: the firmware of chip \"%s\", whose dictionary a simulated chip gives out, cannot be read: %s", name, err->message);
        exit(1);
    }
    json = sim_find_dictionary((const uint8_t *)fw, fw_len, &json_len, &at, &zlen);
    if (!json) {
        error_report("sim: no Klipper dictionary in %s: chip \"%s\" cannot be simulated (emulate it)", s->sim_fw, name);
        exit(1);
    }
    c->board = s;
    c->mcu = &s->mcu[s->chip];
    sim_dict_value(json, "version", c->version, sizeof(c->version));
    sim_dict_value(json, "MCU", c->mcu_name, sizeof(c->mcu_name));
    more = ks_dict_augment(json, json_len, name, &c->added);
    if (more) {
        uLongf zcap = compressBound(strlen(more));

        c->blob = g_malloc(zcap);
        compress2(c->blob, &zcap, (const Bytef *)more, strlen(more), 9);
        c->blob_len = zcap;
    } else {
        c->blob = g_memdup2(fw + at, zlen);
        c->blob_len = zlen;
        c->as_firmware = true;
    }
    mine.opaque = c;
    c->k = ksim_new(&mine, name, more ?: json, strlen(more ?: json), c->blob, c->blob_len, sim_move_count(c->mcu_name));
    g_free(json);
    if (!c->k) {
        error_report("sim: the dictionary in %s is not one a simulated chip can speak by (no CLOCK_FREQ, or no identify)", s->sim_fw);
        exit(1);
    }
    c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sim_run, c);
    c->restart_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sim_restart_now, c);
    s->sim = c;
    /* the processor never starts */
    CPU(c->mcu->armv7m.cpu)->start_powered_off = true;
    gd32_sim(c->mcu, sim_rx);
    qemu_register_reset(sim_chip_reset, c);
    info_report("simulated chip \"%s\": Klipper %s for %s at %.0f Hz, from %s%s", name, c->version, c->mcu_name, c->k->freq, s->sim_fw,
                c->added ? "; commands without a model are named in the dictionary's static strings" : "; the dictionary as the firmware has it");
}

/* for whoever asks (qom-get /machine sim-state): "emulated", or what the simulated chip is doing */
static char *boards_get_sim_state(Object *obj, Error **errp)
{
    BoardState *s = BOARDS_MACHINE(obj);
    SimChip *c = s->sim;
    int i, objects = 0;

    if (!c) {
        return g_strdup("emulated");
    }
    for (i = 0; i < c->k->noid; i++) {
        objects += c->k->oid[i] != NULL;
    }
    return g_strdup_printf("simulated state=%s%s%s%s version=%s mcu=%s freq=%.0f objects=%d commands=%" PRIu64 " steps=%" PRIu64
                           " late=%" PRIu64 " moves=%d/%d wakes=%" PRIu64 " unmodelled=%d",
                           c->k->shutdown ? "shutdown" : c->k->configured ? "configured" : "waiting",
                           c->k->shutdown ? " error=\"" : "", c->k->shutdown ? c->k->error : "", c->k->shutdown ? "\"" : "",
                           c->version, c->mcu_name, c->k->freq, objects, c->k->commands, c->k->steps, c->k->too_close,
                           c->k->moves, c->k->move_count, c->runs, c->added);
}

static char *boards_get_sim(Object *obj, Error **errp)
{
    return g_strdup(BOARDS_MACHINE(obj)->sim_fw ?: "");
}

static void boards_set_sim(Object *obj, const char *value, Error **errp)
{
    BoardState *s = BOARDS_MACHINE(obj);

    g_free(s->sim_fw);
    s->sim_fw = value[0] ? g_strdup(value) : NULL;
}
