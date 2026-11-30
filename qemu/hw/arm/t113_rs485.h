/*
 * The boards on a Creality printer's RS-485 line (t113_rs485.c), for a model of whatever
 * the line hangs on: the T113's UART, or a controller chip's second UART (the K2's extruder
 * motor is behind its tool head's chip).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_T113_RS485_H
#define HW_ARM_T113_RS485_H

typedef struct Rs485Line Rs485Line;

/*
 * A line with the boards that `description` tells of (lines as in an rs485-boards file);
 * NULL, with *bad set to the line not understood, when it cannot be read.
 */
Rs485Line *t113_rs485_line_new(const char *description, char **bad);
/*
 * A byte from whoever speaks on the line.  When it ends a frame that boards answer, their
 * answers, one after another, are put into `out` (of `max` bytes): how many bytes.
 */
int t113_rs485_line_byte(Rs485Line *l, uint8_t byte, uint8_t *out, int max);

#endif
