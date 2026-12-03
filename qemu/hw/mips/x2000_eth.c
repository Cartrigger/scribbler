/*
 * The K1 Max's Ethernet PHY, a Realtek RTL8201F, behind the SoC's GMAC (QEMU's NPCM GMAC model
 * answers the MAC's registers and hands MDIO to this), and a trace of what touches Ethernet:
 * pin functions and levels, clock gates, MDIO, PHY resets.
 *
 * The PHY, from Realtek's RTL8201F datasheet (rev. 1.4):
 *   - identifier 001c:c816; BMCR 0x3100 (100 Mbit/s, auto-negotiation, full duplex), BMSR 0x7849
 *     plus link (bit 2, latched low: a drop is seen once even if the link is back) and
 *     auto-negotiation complete (bit 5); ANAR 0x01e1;
 *   - register 31 selects a page for registers 0..30 (the datasheet names "page 0 register 13",
 *     "page 4 register 16", "page 7 register 16"): page 7 register 16 (RMSR) holds RMII mode
 *     (bit 3) and the direction of the 50 MHz reference clock (bit 12), both latched from strap
 *     pins (RXDV, RXD3/CLK_CTL) at power-on and at a hardware reset; register 24 bit 15 is
 *     link-down power saving (default on);
 *   - BMCR bit 15 software reset (registers 0 and 1 to their defaults), bit 11 power down (MDIO
 *     still answers), bit 10 isolate (MDIO still answers), bit 9 restart auto-negotiation;
 *   - PHYRSTB low resets the chip (at least 10 ms); 150 ms after power-on MDIO answers.
 * Not from the datasheet (chosen): auto-negotiation takes 1.5 s; the straps latch RMII mode and
 * "reference clock output" (what an emulated board can do: it has no pin levels for them); the
 * PHY answers at MDIO address 0 (a real K1 Max's log says "PHY ID 001cc816 at 0"); nothing
 * answers at other addresses (reads 0xffff, as a bus with a pull-up).
 *
 * Board wiring: PHYRSTB on a SoC GPIO (eth-phy-reset, default PC05: soc_mac_driver.sh's
 * mac0_phy_reset_gpio). eth-phy-power=PIN makes the PHY's supply follow an output pin (high:
 * powered) - a what-if for tests, not known wiring of any board. With it and the environment's
 * SCRIBBLER_ETH_PHY_WEDGE=1, a supply that comes back while PHYRSTB is already high (against the
 * datasheet's power-on sequence) leaves the PHY linked on the wire but its MDIO reading 0 until
 * PHYRSTB is pulsed - another what-if, for trying recoveries on a state like a real report's.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "system/reset.h"
#include "net/net.h"
#include "hw/net/npcm_gmac.h"
#include "x2000.h"

#define PHY_ADDR        0
#define AN_NS           1500000000LL    /* auto-negotiation */
#define POWERON_NS      150000000LL     /* power-on to MDIO */

#define CPM_CLKGR0      0x20
#define CPM_CLKGR1      0x28

typedef struct X2000Eth {
    X2000State *s;
    NPCMGMACState *gmac;
    FILE *trace;

    int reset_pin, power_pin;           /* GPIO numbers, -1: none */
    uint32_t watch[X2000_NGPIO];        /* pins whose changes are traced */
    uint32_t seen_intr[X2000_NGPIO], seen_mask[X2000_NGPIO], seen_pat1[X2000_NGPIO],
             seen_pat0[X2000_NGPIO], seen_level[X2000_NGPIO];
    bool seen_valid;

    /* the PHY */
    bool powered, in_reset, cable;
    bool wedge_on_bad_power_up;         /* what-if: see eth-phy-power (SCRIBBLER_ETH_PHY_WEDGE) */
    bool wedged;                        /* ... and it happened: MDIO reads 0 until PHYRSTB is pulsed */
    int64_t alive_at;                   /* virtual time from which MDIO answers */
    bool link;                          /* link with the other end now */
    bool link_dropped;                  /* BMSR's link bit latched low since the last read */
    uint16_t page;
    uint16_t regs[8][31];               /* pages 0..7, registers 0..30 */
    QEMUTimer *an_timer;
} X2000Eth;

static X2000Eth *eth_of(X2000State *s)
{
    return s->eth;
}

static double now_s(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9;
}

static void G_GNUC_PRINTF(2, 3) tr(X2000Eth *e, const char *fmt, ...)
{
    va_list ap;

    if (!e->trace) {
        return;
    }
    fprintf(e->trace, "[%12.6f] ", now_s());
    va_start(ap, fmt);
    vfprintf(e->trace, fmt, ap);
    va_end(ap);
    fputc('\n', e->trace);
    fflush(e->trace);
}

static const char *pin_name(int n, char *buf)
{
    sprintf(buf, "P%c%02d", 'A' + n / 32, n % 32);
    return buf;
}

int x2000_pin_number(const char *name)
{
    /* "PC05", "PC5", "pc05" */
    if (!name || (name[0] != 'P' && name[0] != 'p')) {
        return -1;
    }
    int port = (name[1] | 0x20) - 'a';
    char *end;
    long pin = strtol(name + 2, &end, 10);

    if (port < 0 || port >= X2000_NGPIO || end == name + 2 || *end || pin < 0 || pin > 31) {
        return -1;
    }
    return port * 32 + pin;
}

/* ---- the PHY ---- */

static uint16_t rmsr_default(void)
{
    /* tx/rx offsets 1111, "data with SSD error"; straps: RMII mode, clock output */
    return 0x0ff2 | 0x0008;
}

static void phy_defaults(X2000Eth *e)
{
    memset(e->regs, 0, sizeof(e->regs));
    e->page = 0;
    e->regs[0][0] = 0x3100;
    e->regs[0][1] = 0x7849;
    e->regs[0][2] = 0x001c;
    e->regs[0][3] = 0xc816;
    e->regs[0][4] = 0x01e1;
    e->regs[0][5] = 0x0001;
    e->regs[0][24] = 0x8000;
    e->regs[0][28] = 0x0006;
    e->regs[4][16] = 0x3300;
    e->regs[7][16] = rmsr_default();
    e->regs[7][19] = 0x0030;
}

static bool phy_alive(X2000Eth *e)
{
    return e->powered && !e->in_reset && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= e->alive_at;
}

static void phy_set_link(X2000Eth *e, bool up, const char *why)
{
    if (up == e->link) {
        return;
    }
    e->link = up;
    if (!up) {
        e->link_dropped = true;
        e->regs[0][1] &= ~0x0024;
        e->regs[0][5] = 0x0001;
        e->regs[0][6] = 0;
    } else {
        e->regs[0][1] |= 0x0024;
        e->regs[0][5] = 0x45e1;         /* the other end: 10/100, both duplexes, pause, acknowledged */
        e->regs[0][6] = 0x0001;
    }
    e->regs[0][30] |= 0x0800;           /* link status change */
    tr(e, "phy: link %s on the wire (%s)", up ? "UP" : "DOWN", why);
}

/* what the link should be now; auto-negotiation is started when it can come up */
static void phy_evaluate(X2000Eth *e, const char *why)
{
    bool can = e->powered && !e->in_reset && e->cable && !(e->regs[0][0] & 0x0800);

    if (!can) {
        timer_del(e->an_timer);
        phy_set_link(e, false, why);
        return;
    }
    if (!e->link && !timer_pending(e->an_timer)) {
        timer_mod(e->an_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + AN_NS);
    }
}

static void phy_an_done(void *opaque)
{
    X2000Eth *e = opaque;

    phy_set_link(e, true, "auto-negotiation done");
}

static void phy_restart_an(X2000Eth *e, const char *why)
{
    timer_del(e->an_timer);
    phy_set_link(e, false, why);
    phy_evaluate(e, why);
}

static uint16_t phy_read(void *opaque, int addr, int reg)
{
    X2000Eth *e = opaque;
    uint16_t v;

    if (addr == PHY_ADDR && e->wedged) {
        v = 0x0000;
    } else if (addr != PHY_ADDR || !phy_alive(e)) {
        v = 0xffff;
    } else if (reg == 31) {
        v = e->page;
    } else {
        v = e->regs[e->page & 7][reg];
        if (e->page == 0 && reg == 1) {
            if (e->link_dropped) {
                v &= ~0x0004;           /* latched low: seen once */
                e->link_dropped = false;
            }
        }
        if (e->page == 0 && reg == 30) {
            e->regs[0][30] &= ~0xe800;  /* read clears */
        }
        if (e->page > 7) {
            v = 0;
        }
    }
    tr(e, "mdio: read  addr %d page %d reg %2d -> %04x", addr, e->page, reg, v);
    return v;
}

static void phy_write(void *opaque, int addr, int reg, uint16_t val)
{
    X2000Eth *e = opaque;

    tr(e, "mdio: write addr %d page %d reg %2d <- %04x%s", addr, e->page, reg, val,
       addr != PHY_ADDR || !phy_alive(e) || e->wedged ? " (no PHY answers)" : "");
    if (addr != PHY_ADDR || !phy_alive(e) || e->wedged) {
        return;
    }
    if (reg == 31) {
        e->page = val & 0xff;
        if (e->page) {
            tr(e, "phy: page %d selected (registers 0..30 now read from it)", e->page);
        }
        return;
    }
    if (e->page > 7) {
        return;
    }
    if (e->page == 0) {
        switch (reg) {
        case 0: {
            uint16_t old = e->regs[0][0];

            if (val & 0x8000) {
                uint16_t keep24 = e->regs[0][24];

                tr(e, "phy: software reset (BMCR bit 15)");
                e->regs[0][0] = 0x3100;
                e->regs[0][1] = (0x7849 & ~0x0024) | (e->regs[0][1] & 0x0024);
                e->regs[0][24] = keep24 | 0x8000;
                phy_restart_an(e, "software reset");
                return;
            }
            e->regs[0][0] = val & ~0x0200;
            if ((val ^ old) & 0x0800) {
                tr(e, "phy: power down %s (BMCR bit 11)", val & 0x0800 ? "ON" : "off");
            }
            if ((val ^ old) & 0x0400) {
                tr(e, "phy: isolate %s (BMCR bit 10)", val & 0x0400 ? "ON" : "off");
            }
            if ((val & 0x0200) || ((val ^ old) & 0x1000)) {
                phy_restart_an(e, "auto-negotiation restarted");
            } else {
                phy_evaluate(e, "BMCR written");
            }
            return;
        }
        case 1: case 2: case 3: case 5: case 6: case 30:
            return;                     /* read only */
        }
    }
    if (e->page == 7 && reg == 16 && val != e->regs[7][16]) {
        tr(e, "phy: RMSR (page 7 reg 16) %04x -> %04x: %s mode, reference clock %s", e->regs[7][16], val,
           val & 8 ? "RMII" : "MII", val & 0x1000 ? "input" : "output");
    }
    e->regs[e->page][reg] = val;
}

static void phy_link(void *opaque, bool up)
{
    X2000Eth *e = opaque;

    e->cable = up;
    tr(e, "phy: cable %s", up ? "connected" : "pulled");
    phy_evaluate(e, up ? "cable connected" : "cable pulled");
}

static bool phy_wire(void *opaque)
{
    X2000Eth *e = opaque;

    return e->link && phy_alive(e) && !e->wedged && !(e->regs[0][0] & 0x0c00) && (e->regs[7][16] & 8);
}

/*
 * Ethernet in use (the machine's "net-links"): the PHY has its link and the driver has the MAC's
 * receiver on (stmmac turns it off when it sees the link go, and while eth0 is down; register 0
 * is the MAC configuration).  Driver not loaded, or eth0 never brought up: not in use.
 */
bool x2000_eth_up(X2000State *s)
{
    X2000Eth *e = s->eth;

    return e && phy_wire(e) && (e->gmac->regs[0] & NPCM_GMAC_MAC_CONFIG_RX_EN);
}

/* power-on or the end of a hardware reset: registers to defaults, straps latched */
static void phy_start(X2000Eth *e, const char *why, int64_t delay)
{
    phy_defaults(e);
    e->alive_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay;
    tr(e, "phy: %s: registers to defaults, straps latched (RMSR %04x)", why, e->regs[7][16]);
    phy_evaluate(e, why);
}

/* ---- pins ---- */

static const char *pin_func(uint32_t intr, uint32_t mask, uint32_t pat1, uint32_t pat0, int i, char *buf)
{
    int f = (pat1 >> i & 1) << 1 | (pat0 >> i & 1);

    if (intr >> i & 1) {
        sprintf(buf, "interrupt(%d)", f);
    } else if (!(mask >> i & 1)) {
        sprintf(buf, "function %d", f);
    } else if (pat1 >> i & 1) {
        sprintf(buf, "gpio in");
    } else {
        sprintf(buf, "gpio out %d", pat0 >> i & 1);
    }
    return buf;
}

void x2000_eth_gpio(X2000State *s, int p)
{
    X2000Eth *e = eth_of(s);
    X2000Gpio *g = &s->gpio[p];
    uint32_t fchg, lchg;
    int i;

    if (!e) {
        return;
    }
    fchg = (g->intr ^ e->seen_intr[p]) | (g->mask ^ e->seen_mask[p]) | (g->pat1 ^ e->seen_pat1[p]) |
           (g->pat0 ^ e->seen_pat0[p]);
    /* an interrupt pin's mask is its interrupt being enabled, not a change of function */
    fchg &= ~(g->intr & e->seen_intr[p] & ~((g->pat1 ^ e->seen_pat1[p]) | (g->pat0 ^ e->seen_pat0[p])));
    lchg = g->level ^ e->seen_level[p];
    if (e->seen_valid) {
        for (i = 0; i < 32; i++) {
            char n[8], a[24], b[24];

            if (!(e->watch[p] >> i & 1) || !((fchg | lchg) >> i & 1)) {
                continue;
            }
            if (fchg >> i & 1) {
                tr(e, "gpio: %s %s -> %s, level %d", pin_name(p * 32 + i, n),
                   pin_func(e->seen_intr[p], e->seen_mask[p], e->seen_pat1[p], e->seen_pat0[p], i, a),
                   pin_func(g->intr, g->mask, g->pat1, g->pat0, i, b), g->level >> i & 1);
            } else {
                tr(e, "gpio: %s level %d (%s)", pin_name(p * 32 + i, n), g->level >> i & 1,
                   pin_func(g->intr, g->mask, g->pat1, g->pat0, i, a));
            }
        }
    }
    e->seen_intr[p] = g->intr;
    e->seen_mask[p] = g->mask;
    e->seen_pat1[p] = g->pat1;
    e->seen_pat0[p] = g->pat0;
    e->seen_level[p] = g->level;

    /* the PHY's reset line (active low) and, as a what-if, its supply */
    if (e->reset_pin >= 0 && e->reset_pin / 32 == p) {
        bool low = !(g->level >> (e->reset_pin % 32) & 1);

        if (low != e->in_reset) {
            e->in_reset = low;
            if (low && e->wedged) {
                e->wedged = false;
                tr(e, "phy: management interface back (PHYRSTB pulsed)");
            }
            tr(e, "phy: PHYRSTB %s", low ? "LOW (held in reset)" : "high (released)");
            if (low) {
                phy_evaluate(e, "hardware reset");
            } else {
                phy_start(e, "hardware reset released", 0);
            }
        }
    }
    if (e->power_pin >= 0 && e->power_pin / 32 == p) {
        bool on = g->level >> (e->power_pin % 32) & 1;

        if (on != e->powered) {
            tr(e, "phy: supply %s (what-if: following %s)", on ? "ON" : "OFF", pin_name(e->power_pin, (char[8]){0}));
            if (on) {
                e->powered = true;
                phy_start(e, "power-on", POWERON_NS);
                if (e->wedge_on_bad_power_up && !e->in_reset) {
                    /*
                     * The datasheet's power-on sequence keeps PHYRSTB low until 80 us after the
                     * 3.3 V supply is stable; here it was high all along. What-if: the PHY links on
                     * the wire but its management interface reads 0 until PHYRSTB is pulsed.
                     */
                    e->wedged = true;
                    tr(e, "phy: supply came back with PHYRSTB high: WEDGED (what-if: MDIO reads 0 until PHYRSTB is pulsed)");
                }
            } else {
                e->powered = false;
                phy_evaluate(e, "power off");
            }
        }
    }
}

void x2000_eth_cpm(X2000State *s, hwaddr reg, uint32_t old, uint32_t val)
{
    X2000Eth *e = eth_of(s);

    if (!e || old == val) {
        return;
    }
    if (reg == CPM_CLKGR0 || reg == CPM_CLKGR1) {
        tr(e, "cpm: CLKGR%d %08x -> %08x (gated now: +%08x, ungated: -%08x)", reg == CPM_CLKGR1, old, val,
           val & ~old, old & ~val);
    } else {
        tr(e, "cpm: %03x %08x -> %08x", (unsigned)reg, old, val);
    }
}

static void eth_reset(void *opaque)
{
    X2000Eth *e = opaque;
    int p;

    e->powered = true;                  /* both lines read high (pull-ups) until driven */
    e->in_reset = false;
    e->wedged = false;
    timer_del(e->an_timer);
    e->link = false;
    e->link_dropped = false;
    e->cable = !qemu_get_queue(e->gmac->nic)->link_down;
    for (p = 0; p < X2000_NGPIO; p++) {
        e->seen_intr[p] = e->s->gpio[p].intr;
        e->seen_mask[p] = e->s->gpio[p].mask;
        e->seen_pat1[p] = e->s->gpio[p].pat1;
        e->seen_pat0[p] = e->s->gpio[p].pat0;
        e->seen_level[p] = e->s->gpio[p].level;
    }
    e->seen_valid = true;
    tr(e, "machine reset");
    /* the board's pull-ups: the reset line (and the what-if supply) read high until driven */
    if (e->reset_pin >= 0) {
        qemu_set_irq(e->s->gpio_in[e->reset_pin], 1);
    }
    if (e->power_pin >= 0) {
        qemu_set_irq(e->s->gpio_in[e->power_pin], 1);
    }
    if (e->powered) {
        phy_start(e, "power-on", 0);
    }
}

void x2000_eth_init(X2000State *s, NPCMGMACState *gmac)
{
    X2000Eth *e = g_new0(X2000Eth, 1);
    const char *w;
    g_auto(GStrv) parts = NULL;

    /* the machine's options, else the environment (the launcher has no place for them) */
    if (!s->eth_trace && getenv("SCRIBBLER_ETH_TRACE")) {
        s->eth_trace = g_strdup(getenv("SCRIBBLER_ETH_TRACE"));
    }
    if (!s->eth_trace_pins && getenv("SCRIBBLER_ETH_TRACE_PINS")) {
        s->eth_trace_pins = g_strdup(getenv("SCRIBBLER_ETH_TRACE_PINS"));
    }
    e->wedge_on_bad_power_up = s->eth_phy_wedge ||
                               (getenv("SCRIBBLER_ETH_PHY_WEDGE") && *getenv("SCRIBBLER_ETH_PHY_WEDGE") == '1');
    if (!s->eth_phy_power && getenv("SCRIBBLER_ETH_PHY_POWER")) {
        s->eth_phy_power = g_strdup(getenv("SCRIBBLER_ETH_PHY_POWER"));
    }
    w = s->eth_trace_pins && *s->eth_trace_pins ? s->eth_trace_pins : "all";
    parts = g_strsplit(w, ",", -1);
    e->s = s;
    e->gmac = gmac;
    e->reset_pin = x2000_pin_number(s->eth_phy_reset ? s->eth_phy_reset : "PC05");
    e->power_pin = s->eth_phy_power && *s->eth_phy_power ? x2000_pin_number(s->eth_phy_power) : -1;
    if (s->eth_phy_power && *s->eth_phy_power && e->power_pin < 0) {
        error_report("eth-phy-power: not a pin name: %s", s->eth_phy_power);
        exit(1);
    }
    for (char **t = parts; *t; t++) {
        if (!strcmp(*t, "all")) {
            memset(e->watch, 0xff, sizeof(e->watch));
        } else if (strlen(*t) == 2 && (t[0][0] | 0x20) == 'p' && (t[0][1] | 0x20) >= 'a' && (t[0][1] | 0x20) < 'a' + X2000_NGPIO) {
            e->watch[(t[0][1] | 0x20) - 'a'] = 0xffffffff;
        } else if (x2000_pin_number(*t) >= 0) {
            int n = x2000_pin_number(*t);
            e->watch[n / 32] |= 1u << (n % 32);
        } else if (**t) {
            error_report("eth-trace-pins: not a port or pin: %s", *t);
            exit(1);
        }
    }
    if (s->eth_trace && *s->eth_trace) {
        e->trace = fopen(s->eth_trace, "a");
        if (!e->trace) {
            error_report("eth-trace: cannot open %s", s->eth_trace);
            exit(1);
        }
    }
    e->an_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, phy_an_done, e);
    gmac->phy_opaque = e;
    gmac->phy_read = phy_read;
    gmac->phy_write = phy_write;
    gmac->phy_link = phy_link;
    gmac->phy_wire = phy_wire;
    s->eth = e;
    qemu_register_reset(eth_reset, e);
}
