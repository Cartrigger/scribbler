/*
 * The Allwinner T113's DMA controller (t113_dma.c), for the machine and for the models of
 * the devices that have a request line to it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_T113_DMA_H
#define HW_ARM_T113_DMA_H

#include "system/memory.h"
#include "hw/core/irq.h"

typedef struct T113Dma T113Dma;

/*
 * A device on one of the controller's request lines.  The controller calls these when a
 * channel on that line runs: `put` hands the device bytes (how many did it take?), `get` asks
 * it for up to `len` (how many did it give?).  A device that takes or gives none is waited
 * for: it says "again" with t113_dma_request().
 */
typedef struct T113DmaPort {
    int (*put)(void *opaque, const uint8_t *buf, int len);
    int (*get)(void *opaque, uint8_t *buf, int len);
    void *opaque;
} T113DmaPort;

T113Dma *t113_dma_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq);
void t113_dma_reset(T113Dma *d);
void t113_dma_connect(T113Dma *d, unsigned line, const T113DmaPort *port);
/* the device on this line can take or give bytes again */
void t113_dma_request(T113Dma *d, unsigned line);

#endif
