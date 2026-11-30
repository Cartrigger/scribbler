/*
 * The Allwinner T113's CAN controller (t113_can.c), for the machine and for whatever is put
 * on the bus beside it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_T113_CAN_H
#define HW_ARM_T113_CAN_H

#include "system/memory.h"
#include "hw/core/irq.h"

typedef struct T113Can T113Can;

/* a frame as it is on the bus: classic CAN, up to 8 bytes */
typedef struct T113CanFrame {
    uint32_t id;                /* 11 bits, or 29 with `extended` */
    bool extended, remote;
    uint8_t len;
    uint8_t data[8];
} T113CanFrame;

T113Can *t113_can_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq);
void t113_can_reset(T113Can *c);
/*
 * The other nodes of the bus: `sent` is called with each frame the controller has put on the
 * bus (when it is out, a frame time after the request).  Without it the bus is empty; either
 * way every frame is acknowledged, as if a silent node were there.
 */
void t113_can_listen(T113Can *c, void (*sent)(void *opaque, const T113CanFrame *f), void *opaque);
/* a frame from another node; false when the controller cannot take it now (its buffer is
   full, or it is being reset or is not running) */
bool t113_can_receive(T113Can *c, const T113CanFrame *f);
/* how many more frames t113_can_receive() would take now */
int t113_can_room(T113Can *c);
/* counts and the last frames, as JSON (the caller frees it) */
char *t113_can_status(T113Can *c);
/* print each frame (1) and each register access (2) to stderr */
void t113_can_trace(T113Can *c, int level);

#endif
