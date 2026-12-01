/*
 * Creality's CFS, the filament box with four spools (creality_cfs.c): one to four of them on
 * a printer's RS-485 line, as boards that answer the bus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_CREALITY_CFS_H
#define HW_ARM_CREALITY_CFS_H

#define CFS_BOXES_MAX   4
#define CFS_FRAME_MAX   (3 + 255)
#define CFS_REPLIES_MAX 8

typedef struct Cfs Cfs;

/* a frame a box sends, and how long after now its first byte goes out */
typedef struct CfsReply {
    int len;
    int64_t delay_ns;
    uint8_t data[CFS_FRAME_MAX];
} CfsReply;

/*
 * What the boxes and the simulated machine tell each other.  The boxes are in the emulator
 * of the printer's Linux board (the RS-485 line is its UART), the machine in the emulators
 * of the controller chips (printer_boards.c): they share a file with this in it, beside the
 * machine's "world" file and in its manner - every field has one writer.
 */
typedef struct CfsLink {
    /* written by the board's emulator, from the boxes */
    uint32_t box_seq;               /* counts up while boxes are there */
    int32_t at_toolhead;            /* filament from a box is in the tool head's switch: 0 none, else 1 + 4 * box + slot */
    /* written by the emulator of the printer's first chip, from the machine */
    uint32_t machine_seq;           /* counts up while the machine is there */
    uint32_t cuts;                  /* how often the cutter's lever has been pushed home */
    int32_t cut_pressed;            /* it is pushed home now (for the chip that has the cutter's switch) */
    int32_t reserved;
    double e_mm;                    /* the extruder: mm of filament it has pushed since the start (less what it pulled back) */
    /*
     * For a feed unit with a filament a hot end (creality_nano.c; a printer with a nozzle changer).
     * From the unit: a bit for each hot end whose filament reaches the place of the head's switch.
     * From the machine: the hot end in the head (-1: none), and whether the head's gears have its
     * filament to move (it is mounted, and the head is not in the rack fetching or putting it back).
     */
    int32_t loaded;
    int32_t in_head;
    int32_t gripped;
    int32_t reserved2;
} CfsLink;

Cfs *cfs_new(void);
void cfs_free(Cfs *c);
/* one line of a description of the boxes (creality_cfs.c has the format); false: not understood */
bool cfs_describe(Cfs *c, const char *line);
int cfs_boxes(const Cfs *c);

/*
 * A whole frame from the printer (f7 ... CRC, `len` bytes) at time `now` (ns): the frames the
 * boxes say back at once or after a delay.  How many.
 */
int cfs_frame(Cfs *c, int64_t now, const uint8_t *f, int len, CfsReply out[CFS_REPLIES_MAX]);
/*
 * Time has passed: the boxes' motors run, operations end.  The frames that are due by that
 * (answers to commands that take their time).  How many.
 */
int cfs_step(Cfs *c, int64_t now, CfsReply out[CFS_REPLIES_MAX]);
/* when cfs_step wants to be called next, as ns from `now`; -1: not before the next frame */
int64_t cfs_wake(const Cfs *c);

/* from the machine: where the extruder is, how often the cutter has cut */
void cfs_machine(Cfs *c, double e_mm, uint32_t cuts);
/* to the machine: filament in the tool head's switch (0, or 1 + 4 * box + slot) */
int cfs_at_toolhead(const Cfs *c);

/*
 * What a person does to a box while it runs, one word: cfs1a=out (the spool of box 1's slot A
 * is taken out), =in (put back), =empty (it runs out), =jam (it is stuck), =ok; cfs1=off
 * (the box's cable is pulled), =on; cfs1_temp=30, cfs1_humidity=55.  False: not understood.
 */
bool cfs_control(Cfs *c, int64_t now, const char *word);
/*
 * How the boxes stand, as description lines to give them again at the next start ("state",
 * "left"), into `out`.  False while a motor runs: not a moment to write it down.
 */
bool cfs_save(const Cfs *c, char *out, int max);
/* everything about the boxes at this moment, as JSON, into `out` */
void cfs_status(const Cfs *c, char *out, int max);

/* the K1 family's CFS-C kit (cfsc_kit.c): a box that has no address yet, by its number and kind */
bool cfs_box_unaddressed(const Cfs *c, int i, uint8_t uid[12], uint8_t *kind);
/* the contents of a box's state push: address, climate, the slots' and the joint's switches */
bool cfs_box_sensors(const Cfs *c, int i, uint8_t *addr, int *temp, int *humidity, uint8_t *slots, uint8_t *joint);
/* the cutter module: its blade cuts at mm from the hubs; its light barrier sees filament at mm; where it is */
void cfs_cut_at(Cfs *c, double mm);
bool cfs_filament_at(const Cfs *c, double mm);
double cfs_module_at(const Cfs *c);

#endif
