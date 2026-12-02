/*
 * A filament unit of Creality's as its own chip sees it (unit_frame.c): the frame every such
 * unit shares - the chip, its flash kept in a file, our boot loader and the unit's program put
 * in, the program's console read from its SEGGER RTT block, the file shared with the simulated
 * machine (CfsLink), the store of how the unit was left, the properties a person uses, and how
 * far behind the host's time the chip runs - and, described by a UnitBoard, the board of one
 * kind of unit: what is on the chip's pins (nano_board.c, ...).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_UNIT_FRAME_H
#define HW_ARM_UNIT_FRAME_H

#include "hw/core/boards.h"
#include "chardev/char-fe.h"
#include "gd32f303.h"
#include "creality_cfs.h"

typedef struct UnitFrame UnitFrame;

/* the link to the printer: which of the chip's peripherals is the unit's bus */
typedef enum { UNIT_LINK_USART1, UNIT_LINK_CAN0 } UnitLink;

/*
 * One kind of unit's board.  The frame owns everything that is not physics; the board says
 * what its chip is and what hangs on its pins.  Callbacks a board does not need may be NULL.
 */
typedef struct UnitBoard {
    const char *name;                   /* board=NAME */
    const char *title;                  /* for the machine's description and the status ("CFS nano") */
    uint32_t flash_size;                /* the chip's flash, bytes */
    uint32_t program;                   /* where the unit's program begins in it (an offset; our loader is below) */
    uint32_t loader_max;                /* our loader's room from the flash's start (what is above it, up to the program, is kept) */
    uint32_t data_pages;                /* bytes at the flash's end the program keeps its own data in (a program put in must end before) */
    UnitLink link;
    size_t state_size;                  /* bytes of the board's own state (UnitFrame.b), zeroed */
    const char *control_prefix;         /* the control words that are the board's ("nano": nano_a=out, nano=off) */

    /* before the description is read: defaults */
    void (*init)(UnitFrame *u);
    /* a line of the description (or, store true, of the store file): false when it is not understood */
    bool (*describe)(UnitFrame *u, const char *line, bool store);
    /* after the description, the store and the chip are there: the pins' first levels */
    void (*start)(UnitFrame *u);
    /* the chip's reset (power-on, AIRCR): the frame has reset the chip and forgotten the pins' levels */
    void (*reset)(UnitFrame *u);
    void (*pin_out)(UnitFrame *u, int pin, int level, int was);         /* a pin the chip drives changed (-1: let go) */
    unsigned (*adc_read)(UnitFrame *u, int channel);
    void (*dma_frame)(UnitFrame *u, int channel, const uint16_t *data, int n);
    void (*tick)(UnitFrame *u, int64_t now);                            /* every UNIT_TICK_NS, after the machine's side was read */
    void (*machine)(UnitFrame *u, double e_delta, bool cut, int in_head, bool gripped);  /* what the machine did since the last tick */
    /* a control word of the board's (`what` after "PREFIX_x=" or "PREFIX=", `slot` -1 for the latter); false + errp: not understood */
    bool (*control)(UnitFrame *u, int slot, const char *what, Error **errp);
    bool (*resting)(UnitFrame *u);      /* nothing moves: the store may be written */
    void (*save)(UnitFrame *u, char *out, int max);                     /* the store's lines */
    void (*status)(UnitFrame *u, GString *o);                           /* the board's part of the status JSON, each item with ", " before */
    int (*loaded)(UnitFrame *u);        /* CfsLink.loaded: a bit a hot end whose filament reaches the head's switch */
    int (*at_toolhead)(UnitFrame *u);   /* CfsLink.at_toolhead */
} UnitBoard;

#define UNIT_TICK_NS    (2 * SCALE_MS)
#define UNIT_PINS       (GD32_NPORT * 16)

struct UnitFrame {
    MachineState parent_obj;
    GD32State chip;
    const UnitBoard *board;
    void *b;                            /* the board's state */
    char *board_name, *desc_path, *flash_path, *loader_path, *program_path, *link_path, *store_path;
    uint32_t index;                     /* which of the printer's units (ScribblerClock.unit_pct) */
    uint32_t box;                       /* which of its filament boxes (CfsLink.at_toolhead) */
    uint8_t uid[12];
    char version[26];                   /* the 25 characters the loader says: board, "-", program */
    bool has_unit_line;
    uint8_t self_start;                 /* "selfstart": the loader's own start after so many seconds (0: none) */

    int level[UNIT_PINS];               /* the chip's pins as it drives them; -1: not */
    CfsLink *link, own_link;
    double e_seen;
    uint32_t cuts_seen;
    bool machine_seen;
    bool off;                           /* the cable is out */
    int64_t moved_at;                   /* when something last moved (the store waits for rest) */
    unsigned noise;
    bool pin_log;

    /* a unit on CAN: its bus, CAN frames as records (bxcan.h) on -serial 0 */
    CharFrontend bus;
    uint8_t bus_in[BXCAN_RECORD];
    int bus_have;

    /* the program's log and shell (unit_frame.c console_look()) */
    CharFrontend console;
    bool has_console;
    uint32_t rtt;
    int64_t rtt_looked;
    uint8_t typed[64];
    int ntyped;

    QEMUTimer *tick;
    bool flash_dirty;
    int64_t flash_at;
    char stored[512];
    bool store_held;                    /* the board does not want the store written yet */

    /* how far behind the host's time the chip runs (as the printer's chips and the i8's core) */
    QEMUTimer *lag_timer;
    int64_t lag_us, lag_max_us, lag_sum_us, lag_ticks, lag_behind_ticks, lag_since, lag_report_at, lag_slow_since;
    int lag_pct, lag_max_pct, lag_peak_pct, lag_peak_us;
};

/* the program runs: it has pointed the chip at its own vector table (our loader leaves it at the flash's start) */
bool unit_running(UnitFrame *u);
/* the board drives one of the chip's pins (-1: lets go) */
void unit_set_pin(UnitFrame *u, int pin, int level);
/* an ADC reading of so many volts (3.3 V reference), with a few counts of noise */
unsigned unit_volts(UnitFrame *u, double v);
/* the chip's RAM */
uint8_t *unit_ram(UnitFrame *u);

extern const UnitBoard unit_board_nano, unit_board_nano_can, unit_board_lite, unit_board_mini, unit_board_cfs;

#endif
