/*
 * The K1 family's CFS-C kit on its CAN bus (cfsc_kit.c): the frame layer and the devices
 * behind the printer's USB-to-CAN adapter.  Plain C, no QEMU in it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MIPS_CFSC_KIT_H
#define HW_MIPS_CFSC_KIT_H

#include "hw/arm/creality_cfs.h"

/* a classic CAN frame: 11-bit identifier, up to 8 bytes */
typedef struct KitCan {
    uint32_t id;
    uint8_t len;
    uint8_t data[8];
} KitCan;

/* a frame a device puts on the bus, so long after now */
typedef struct KitOut {
    KitCan f;
    int64_t delay_ns;
} KitOut;

#define KIT_OUT_MAX     64

typedef struct CfsKit CfsKit;

/* the kit with this box model (its boxes with versions "cfsc..."; NULL: none) and a cutter module */
CfsKit *kit_new(Cfs *box);
void kit_free(CfsKit *k);
/* the time one CAN frame of `len` data bytes takes on the kit's bus (1 Mbit/s), ns */
int64_t kit_frame_ns(int len);
/* a frame the printer put on the bus at `now`: what the devices say (how many) */
int kit_frame(CfsKit *k, int64_t now, const KitCan *in, KitOut out[KIT_OUT_MAX]);
/* time has passed: what the devices say by themselves, and answers that took their time */
int kit_step(CfsKit *k, int64_t now, KitOut out[KIT_OUT_MAX]);
/* when kit_step wants to be called next, ns from the last call */
int64_t kit_wake(const CfsKit *k);
/* the module as JSON, into `out` */
void kit_status(const CfsKit *k, char *out, int max);
/* the person at the module: "cfs_cutter=off" (its cable pulled), "=on" */
bool kit_control(CfsKit *k, const char *word);

#endif
