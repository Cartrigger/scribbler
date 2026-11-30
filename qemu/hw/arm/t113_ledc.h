/*
 * The Allwinner T113's LED strip controller (t113_ledc.c), for the machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_T113_LEDC_H
#define HW_ARM_T113_LEDC_H

#include "system/memory.h"
#include "hw/core/irq.h"

typedef struct T113Ledc T113Ledc;

T113Ledc *t113_ledc_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq);
void t113_ledc_reset(T113Ledc *d);
/* what the strip shows, as JSON (the caller frees it) */
char *t113_ledc_status(T113Ledc *d);
/* print each frame sent to the strip (1) and each register access (2) to stderr */
void t113_ledc_trace(T113Ledc *d, int level);

#endif
