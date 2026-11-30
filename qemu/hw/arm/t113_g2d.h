/*
 * The Allwinner T113's 2D accelerator (t113_g2d.c), for the machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_T113_G2D_H
#define HW_ARM_T113_G2D_H

#include "system/memory.h"
#include "hw/core/irq.h"

typedef struct T113G2d T113G2d;

/* a device's address to the memory's (the IOMMU's tables); 0 where nothing is mapped */
typedef uint32_t T113G2dTranslate(void *opaque, uint32_t addr);

T113G2d *t113_g2d_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq, T113G2dTranslate *translate, void *opaque);
void t113_g2d_reset(T113G2d *g);
/* print each job (1) and each register access (2) to stderr */
void t113_g2d_trace(T113G2d *g, int level);

#endif
