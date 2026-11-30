/*
 * Creality's CFS nano, the K3's "Filament Feed System" (creality_nano.c): a feed unit for four
 * filaments on a printer's RS-485 line, as a board that answers the bus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_CREALITY_NANO_H
#define HW_ARM_CREALITY_NANO_H

#include "creality_cfs.h"       /* CfsReply, and CfsLink: what the unit shares with the simulated machine */

typedef struct Nano Nano;

Nano *nano_new(void);
void nano_free(Nano *n);
/* one line of a description of the unit (creality_nano.c has the format); false: not understood */
bool nano_describe(Nano *n, const char *line);
/* a line of a description is the unit's (and not a filament box's or another board's) */
bool nano_word(const char *word);
/* a unit has been described */
bool nano_there(const Nano *n);

/* a whole frame from the printer at time `now` (ns): the frames the unit says back. How many. */
int nano_frame(Nano *n, int64_t now, const uint8_t *f, int len, CfsReply out[CFS_REPLIES_MAX]);
/* time has passed: motors run, jobs end. The frames due by that. How many. */
int nano_step(Nano *n, int64_t now, CfsReply out[CFS_REPLIES_MAX]);
/* when nano_step wants to be called next, as ns from `now`; -1: not before the next frame */
int64_t nano_wake(const Nano *n);

/*
 * From the machine: where the extruder is, how often the cutter has cut, which hot end is in
 * the tool head (0..3; -1: none) and whether the head's gears have its filament to move (the
 * hot end is mounted and the head is not in the rack putting it back or fetching it).
 */
void nano_machine(Nano *n, double e_mm, uint32_t cuts, int in_head, bool gripped);
/* to the machine: a bit for each hot end whose filament reaches the place of the head's switch */
int nano_loaded(const Nano *n);
/* ... of a printer with one tool head ("heads 1"): a filament is in the head's switch (0, or 1 + channel), as a filament box says it */
int nano_at_toolhead(const Nano *n);
/* the identifier the unit answers with on a CAN bus */
uint16_t nano_can_id(const Nano *n);

/*
 * What a person does to the unit while it runs, one word: nano_a=out (the filament of inlet A
 * is pulled out), =in (one is pushed in), =empty (the spool runs out: its end passes the
 * inlet), =jam, =ok; nano=off (the cable is pulled), =on.  False: not understood.
 */
bool nano_control(Nano *n, int64_t now, const char *word);
/* how the unit stands, as description lines for the next start ("at"); false while it moves */
bool nano_save(const Nano *n, char *out, int max);
/* everything about the unit at this moment, as JSON */
void nano_status(const Nano *n, char *out, int max);

#endif
